/*
 * dsTCP.c
 *
 * Created: 05/04/2025 
 *  Author: Sofian
 */ 

#include "dsTCP.h"
#include "datastream.h"

/* Standard includes. */
#include <stdint.h>
#include <string.h>

#if (DS_PLATFORM == ESP32)
#include <sys/select.h>
#endif

#include "dsRegisters.h"
#include "dsParameters.h"

TaskHandle_t dsTCPTaskHandle = NULL;

/*
 * Static function prototypes
 */
static void prvdsTCPTask(void *pvParameters);
static int32_t dsTCPRecv( dsSocket_t xSocket, void *pvBuffer, size_t uxBufferLength, BaseType_t xFlags);
static int32_t dsTCPSend( dsSocket_t xSocket, const void * pvBuffer, size_t uxDataLength, BaseType_t xFlags );
static int32_t dsTCPSendAll( dsSocket_t xSocket, const uint8_t * pucBuffer, size_t uxDataLength );

/**
 * @brief Creates and starts the TCP datastream FreeRTOS task.
 *
 * This function initializes the datastream subsystem and then creates
 * a FreeRTOS task responsible for handling TCP datastream operations.
 * If the task creation fails, the function enters an infinite loop.
 *
 * The task is created with the following parameters:
 * - Task function: prvdsTCPTask
 * - Task name: DS_TCP_TASK_NAME
 * - Stack size: DS_TCP_TASK_STACK_SIZE
 * - Task parameter: DS_TCP_PORT (cast to void *)
 * - Priority: DS_TCP_TASK_PRIORITY
 * - Task handle: dsTCPTaskHandle
 */
void dsTCPTaskCreate(void)
{
    // initialize the datastream
    dsInitialize();

    if (xTaskCreate(
            prvdsTCPTask, DS_TCP_TASK_NAME, DS_TCP_TASK_STACK_SIZE, (void *)DS_TCP_PORT, DS_TCP_TASK_PRIORITY, &dsTCPTaskHandle)
        != pdPASS) {
        while (1) {;}
    }
    
    /* Register the TCP datastream task with control interface system */
    dsRegisterControlTask(dsTCPTaskHandle, ds_control_TCP_DATASTREAM, DS_TCP_TASK_NAME);
}

/**
 * @brief Gracefully shuts down and closes a TCP socket.
 *
 * This function performs a graceful shutdown of the specified socket by disabling
 * both send and receive operations using shutdown(), and then closes the socket
 * descriptor to release associated resources.
 *
 * @param sock The file descriptor of the socket to be shut down and closed.
 */
#if (DS_PLATFORM == ESP32)
static void dsGracefulShutdown(int sock)
{
    shutdown(sock, SHUT_RDWR);
    close(sock);
}
#else
static void dsGracefulShutdown( dsSocket_t xSocket )
{
    TickType_t xTimeOnShutdown;
    
    /* Reduced timeout to prevent long hangs */
    #define cmdSHUTDOWN_DELAY	( pdMS_TO_TICKS( 1000 ) )

    /* Check if socket is valid before attempting shutdown */
    if( xSocket == FREERTOS_INVALID_SOCKET )
    {
        return;
    }

    /* Initiate a shutdown in case it has not already been initiated. */
    FreeRTOS_shutdown( xSocket, FREERTOS_SHUT_RDWR );

    /* Wait for the shutdown to take effect, indicated by FreeRTOS_recv()
    returning an error. */
    xTimeOnShutdown = xTaskGetTickCount();
    do
    {
        if( FreeRTOS_recv( xSocket, NULL, ipconfigTCP_MSS, FREERTOS_MSG_DONTWAIT) < 0 )
        {
            /* Socket properly closed or error occurred */
            break;
        }
        
        /* Yield to other tasks while waiting */
        vTaskDelay( pdMS_TO_TICKS( 10 ) );
        
    } while( ( xTaskGetTickCount() - xTimeOnShutdown ) < cmdSHUTDOWN_DELAY );

    /* Finished with the socket and the task. */
    FreeRTOS_closesocket( xSocket );
}
#endif

/* A socket value that is never a valid socket, on every platform. */
#if (DS_PLATFORM == ESP32)
#define DS_TCP_INVALID_SOCKET   (-1)
#else
#define DS_TCP_INVALID_SOCKET   FREERTOS_INVALID_SOCKET
#endif

/* Listen backlog: one client is served, and one more connection can wait.
 * The second place lets a client connect again directly after its own close,
 * while the stack still finishes the old connection. A real second client
 * that takes this place is refused by the task (see prvdsTCPTask). */
#define DS_TCP_LISTEN_BACKLOG   2

/* Time between the FIN to a refused client and the close of its socket. */
#define DS_TCP_REFUSE_DELAY_MS  10

/* Reply batching: the task reads all the requests that are in the RX buffer
 * (up to DS_TCP_BATCH_MAX), processes them and sends all their replies with one
 * send. A pipelined write of many requests then gives one TCP segment, not one
 * segment for each reply. All TCP sockets share the segment descriptors of the
 * stack, so a client that is lost during such a write holds only one or two of
 * them. One block of replies fills the TX buffer at most, so a send does not
 * wait for space when the client reads its replies. */
#define DS_TCP_BATCH_MAX        (DS_TCP_TX_BUFFER_SIZE / DATASTREAM_OUTPUT_SIZE)

#if (DS_TCP_BATCH_MAX < 1)
#error "DS_TCP_TX_BUFFER_SIZE must hold at least one reply (DATASTREAM_OUTPUT_SIZE)"
#endif

/* Request and reply blocks. Static: they are too large for the task stack, and
 * there is only one TCP datastream task. */
static uint8_t ucRequestBlock[DS_TCP_BATCH_MAX * DATASTREAM_INPUT_SIZE];
static uint8_t ucReplyBlock[DS_TCP_BATCH_MAX * DATASTREAM_OUTPUT_SIZE];

/* State of the served client, as seen when another client is waiting. */
typedef enum
{
    dsTCP_PEER_ALIVE,       // still connected: refuse the waiting client
    dsTCP_PEER_CLOSED,      // closed or in error: serve the waiting client
    dsTCP_PEER_UNKNOWN      // not known yet: decide at the next poll
} dsTCPPeerState_t;

static bool dsTCPSocketValid(dsSocket_t xSocket)
{
    #if (DS_PLATFORM == ESP32)
    return xSocket >= 0;
    #else
    /* FreeRTOS_accept() returns NULL when its timeout expires. */
    return (xSocket != NULL) && (xSocket != FREERTOS_INVALID_SOCKET);
    #endif
}

/**
 * @brief Opens the TCP server socket on the specified port.
 *
 * The socket stays open for the life of the task. It only listens: each
 * client gets its own connected socket from accept(), so a new client can
 * connect while the previous connection is still closing.
 *
 * @param port The port number on which the server listens.
 * @return The listening socket, or DS_TCP_INVALID_SOCKET on failure.
 */
#if (DS_PLATFORM == ESP32)
static dsSocket_t dsOpenTCPServerSocket(uint16_t port)
{
    int sock;
    struct sockaddr_in server_addr;
    int opt = 1;

    sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0)
    {
        DS_LOGE("Unable to create a TCP socket: errno %d", errno);
        return DS_TCP_INVALID_SOCKET;
    }

    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port = htons(port);

    if (bind(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0)
    {
        DS_LOGE("Socket unable to bind: errno %d", errno);
        close(sock);
        return DS_TCP_INVALID_SOCKET;
    }

    if (listen(sock, DS_TCP_LISTEN_BACKLOG) < 0)
    {
        DS_LOGE("Error occurred during listen: errno %d", errno);
        close(sock);
        return DS_TCP_INVALID_SOCKET;
    }

    return sock;
}
#else
static dsSocket_t dsOpenTCPServerSocket(uint16_t port)
{
    struct freertos_sockaddr xBindAddress;
    Socket_t xSocket;
    WinProperties_t xWinProps;

    xSocket = FreeRTOS_socket(FREERTOS_AF_INET, FREERTOS_SOCK_STREAM, FREERTOS_IPPROTO_TCP);
    if (xSocket == FREERTOS_INVALID_SOCKET)
    {
        return DS_TCP_INVALID_SOCKET;
    }

    /* Buffer and window sizes. Connected sockets copy them from this socket
     * when the stack creates them. See DS_TCP_RX_BUFFER_SIZE for the reason
     * of the minimum size. */
    xWinProps.lTxBufSize = DS_TCP_TX_BUFFER_SIZE;
    xWinProps.lTxWinSize = DS_TCP_TX_WINDOW_MSS;
    xWinProps.lRxBufSize = DS_TCP_RX_BUFFER_SIZE;
    xWinProps.lRxWinSize = DS_TCP_RX_WINDOW_MSS;
    FreeRTOS_setsockopt(xSocket, 0, FREERTOS_SO_WIN_PROPERTIES, (void *)&xWinProps, sizeof(xWinProps));

    memset((void *)&xBindAddress, 0x00, sizeof(xBindAddress));
    xBindAddress.sin_port = FreeRTOS_htons(port);

    if (FreeRTOS_bind(xSocket, &xBindAddress, sizeof(xBindAddress)) != 0)
    {
        FreeRTOS_closesocket(xSocket);
        return DS_TCP_INVALID_SOCKET;
    }

    if (FreeRTOS_listen(xSocket, DS_TCP_LISTEN_BACKLOG) != 0)
    {
        FreeRTOS_closesocket(xSocket);
        return DS_TCP_INVALID_SOCKET;
    }

    return xSocket;
}
#endif

/**
 * @brief Takes the next client from the listening socket.
 *
 * @param xListen The listening socket.
 * @param xWait   true: wait until a client connects. false: return at once.
 * @return The connected socket, or DS_TCP_INVALID_SOCKET if no client waits.
 */
static dsSocket_t dsTCPAccept(dsSocket_t xListen, bool xWait)
{
    dsSockaddr_t xClient;
    socklen_t xSize = sizeof(xClient);
    dsSocket_t xNew;

    #if (DS_PLATFORM == ESP32)
    if (!xWait)
    {
        /* accept() blocks, so look first: is a connection waiting? */
        fd_set xReadSet;
        struct timeval xNoWait = { 0, 0 };

        FD_ZERO(&xReadSet);
        FD_SET(xListen, &xReadSet);
        if (select(xListen + 1, &xReadSet, NULL, NULL, &xNoWait) <= 0)
        {
            return DS_TCP_INVALID_SOCKET;
        }
    }
    xNew = accept(xListen, (struct sockaddr *)&xClient, &xSize);
    #else
    /* The receive timeout of a listening socket is the accept() timeout. */
    TickType_t xTimeout = xWait ? portMAX_DELAY : 0U;

    FreeRTOS_setsockopt(xListen, 0, FREERTOS_SO_RCVTIMEO, &xTimeout, sizeof(xTimeout));
    xNew = FreeRTOS_accept(xListen, &xClient, &xSize);
    #endif

    return dsTCPSocketValid(xNew) ? xNew : DS_TCP_INVALID_SOCKET;
}

/**
 * @brief Sets the receive timeout of a new connected socket.
 *
 * The task then returns from a receive at least every DS_TCP_ACCEPT_POLL_MS,
 * to look for a waiting second client.
 */
static void dsTCPConfigureClient(dsSocket_t xSocket)
{
    #if (DS_PLATFORM == ESP32)
    struct timeval xTimeout = { 0, DS_TCP_ACCEPT_POLL_MS * 1000 };

    setsockopt(xSocket, SOL_SOCKET, SO_RCVTIMEO, &xTimeout, sizeof(xTimeout));
    #else
    TickType_t xTimeout = pdMS_TO_TICKS(DS_TCP_ACCEPT_POLL_MS);

    FreeRTOS_setsockopt(xSocket, 0, FREERTOS_SO_RCVTIMEO, &xTimeout, sizeof(xTimeout));
    #endif
}

/**
 * @brief Finds out if the served client is still connected.
 */
static dsTCPPeerState_t dsTCPPeerState(dsSocket_t xSocket)
{
    #if (DS_PLATFORM == ESP32)
    uint8_t ucByte;
    int lResult = recv(xSocket, &ucByte, 1, MSG_PEEK | MSG_DONTWAIT);

    if (lResult > 0)
    {
        /* Data waits; a close can be behind it. The receive loop finds out. */
        return dsTCP_PEER_UNKNOWN;
    }
    if ((lResult < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)))
    {
        return dsTCP_PEER_ALIVE;
    }
    return dsTCP_PEER_CLOSED;
    #else
    /* After the client's FIN the state is CLOSE_WAIT, which is not connected. */
    return (FreeRTOS_issocketconnected(xSocket) == pdTRUE) ? dsTCP_PEER_ALIVE : dsTCP_PEER_CLOSED;
    #endif
}

/**
 * @brief Refuses a second client: ends its connection at once.
 *
 * The client sees the connection closed (end of stream) before it gets a
 * reply, and a reset (RST) for any later packet. It does not wait for a
 * timeout.
 */
static void dsTCPRefuse(dsSocket_t xSocket)
{
    #if (DS_PLATFORM == ESP32)
    /* lwIP sends a reset when it closes a socket with unread data, else a FIN. */
    close(xSocket);
    #else
    /* FreeRTOS_closesocket() alone sends nothing: a client that already sent
     * its request would wait for a reply until its own timeout. So send a FIN
     * first. The IP task has a higher priority and sends it within the short
     * delay; only then free the socket. */
    FreeRTOS_shutdown(xSocket, FREERTOS_SHUT_RDWR);
    vTaskDelay(pdMS_TO_TICKS(DS_TCP_REFUSE_DELAY_MS));
    FreeRTOS_closesocket(xSocket);
    #endif
}

/**
 * @brief TCP server task handler for datastream communication.
 *
 * - Opens one listening socket on the port given in pvParameters.
 * - Serves one client at a time: it receives packets of DATASTREAM_INPUT_SIZE
 *   bytes and processes each one. The replies to all the requests of one read
 *   go out with one send (see DS_TCP_BATCH_MAX). A single request gets its
 *   reply at once.
 * - A client that connects again directly after its own close is served on
 *   its first attempt (the listen backlog keeps a place for it).
 * - A second client that connects while one is served is refused at once.
 *
 * @param pvParameters The port number, cast to a pointer.
 *
 * @note This function is a FreeRTOS task. It deletes itself if the listening
 *       socket cannot be opened.
 */
void prvdsTCPTask(void *pvParameters)
{
    int32_t lBytes, lSent;
    size_t uxReceived;      // bytes in ucRequestBlock (complete requests and the start of the next one)
    size_t uxDone;          // bytes of ucRequestBlock already processed in this read
    size_t uxReplyLength;   // bytes of replies in ucReplyBlock, not yet sent
    TickType_t xLastPoll;   // last time the task looked for a second client
    dsTCPPeerState_t xPeer;

    dsSocket_t listeningSocket, connectedSocket;
    dsSocket_t nextSocket = DS_TCP_INVALID_SOCKET;   // a waiting client, taken from the listen queue

    dsTxPacket txPacket;
    dsRxPacket rxPacket;

    dsInitialize();

    memset(rxPacket.buffer, 0x00, DATASTREAM_INPUT_SIZE);
    memset(txPacket.buffer, 0x00, DATASTREAM_OUTPUT_SIZE);

    /* The strange casting removes compiler warnings on 32-bit machines. */
    listeningSocket = dsOpenTCPServerSocket((uint16_t)((uint32_t)pvParameters) & 0xffffUL);
    if (!dsTCPSocketValid(listeningSocket))
    {
        DS_LOGE("Unable to create a TCP socket: errno %d", errno);
        vTaskDelete(NULL);
    }

    for (;;)
    {
        // Serve the client that the last connection left waiting, or wait for one.
        if (dsTCPSocketValid(nextSocket))
        {
            connectedSocket = nextSocket;
            nextSocket = DS_TCP_INVALID_SOCKET;
        }
        else
        {
            DS_LOGI("Waiting for incoming connection...");
            connectedSocket = dsTCPAccept(listeningSocket, true);
            if (!dsTCPSocketValid(connectedSocket))
            {
                DS_LOGE("Unable to accept connection: errno %d", errno);
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
        }

        DS_LOGI("TCPdatastream Client connected");
        dsTCPConfigureClient(connectedSocket);

        lSent = 0;
        uxReceived = 0U;
        xLastPoll = xTaskGetTickCount();
        while (lSent >= 0)
        {
            // One receive returns all the bytes that are in the RX buffer, up to
            // the free space of the block. It waits only for the first byte, so
            // a single request is processed at once. TCP is a byte stream: a read
            // can end in the middle of a request. Keep that part and complete it
            // with the next read. Dropping it would misalign all later requests.
            lBytes = dsTCPRecv(connectedSocket, &ucRequestBlock[uxReceived],
                               sizeof(ucRequestBlock) - uxReceived, 0);

            if (lBytes > 0)
            {
                uxReceived += (size_t)lBytes;
                uxDone = 0U;
                uxReplyLength = 0U;

                // Process each complete request; collect the replies in one block.
                // The block holds one reply for each request that fits in
                // ucRequestBlock, so it cannot overflow.
                while ((lSent >= 0) && ((uxReceived - uxDone) >= DATASTREAM_INPUT_SIZE))
                {
                    memcpy(rxPacket.buffer, &ucRequestBlock[uxDone], DATASTREAM_INPUT_SIZE);
                    uxDone += DATASTREAM_INPUT_SIZE;

                    // A system command can reset the device at once. Send the
                    // replies of the earlier requests first, so they are not lost.
                    // If this send fails (the client is gone), still process the
                    // command: it was received, as were the requests before it.
                    // The loop then stops (lSent < 0) and the connection closes.
                    if ((rxPacket.contents.type == ds_type_SYS_COMMAND) && (uxReplyLength > 0U))
                    {
                        lSent = dsTCPSendAll(connectedSocket, ucReplyBlock, uxReplyLength);
                        uxReplyLength = 0U;
                    }

                    dsProcessPacket(&rxPacket, &txPacket);
                    memcpy(&ucReplyBlock[uxReplyLength], txPacket.buffer, DATASTREAM_OUTPUT_SIZE);
                    uxReplyLength += DATASTREAM_OUTPUT_SIZE;
                }

                // Send all the replies of this read with one send.
                if ((lSent >= 0) && (uxReplyLength > 0U))
                {
                    lSent = dsTCPSendAll(connectedSocket, ucReplyBlock, uxReplyLength);
                }

                // Move the start of an incomplete request to the front of the block.
                if (uxDone > 0U)
                {
                    uxReceived -= uxDone;
                    memmove(ucRequestBlock, &ucRequestBlock[uxDone], uxReceived);
                }
            }
            else if (lBytes < 0)
            {
                // The client closed the connection, or a socket error.
                DS_LOGI("TCP client connection ended: errno %d", errno);
                break;
            }
            // lBytes == 0: the receive timeout expired. Keep any part of a packet.

            // At each poll interval, look for a second client that waits.
            if ((xTaskGetTickCount() - xLastPoll) >= pdMS_TO_TICKS(DS_TCP_ACCEPT_POLL_MS))
            {
                xLastPoll = xTaskGetTickCount();
                if (!dsTCPSocketValid(nextSocket))
                {
                    nextSocket = dsTCPAccept(listeningSocket, false);
                }

                if (dsTCPSocketValid(nextSocket))
                {
                    xPeer = dsTCPPeerState(connectedSocket);
                    if (xPeer == dsTCP_PEER_CLOSED)
                    {
                        // The served client has left: serve the waiting one.
                        break;
                    }
                    if (xPeer == dsTCP_PEER_ALIVE)
                    {
                        // One client at a time: refuse the second one.
                        DS_LOGI("Second TCP client refused");
                        dsTCPRefuse(nextSocket);
                        nextSocket = DS_TCP_INVALID_SOCKET;
                    }
                    // dsTCP_PEER_UNKNOWN: keep it waiting and decide at the next poll.
                }
            }
        }

        dsGracefulShutdown(connectedSocket);
    }
}

/**
 * @brief Receives data from a TCP socket.
 *
 * The result is the same on every platform:
 *  - more than 0: the number of bytes received;
 *  - 0: the receive timeout expired with no data;
 *  - less than 0: the client closed the connection, or an error occurred.
 *
 * @param xSocket The socket from which to receive data.
 * @param pvBuffer Pointer to the buffer where received data will be stored.
 * @param uxBufferLength The length of the buffer in bytes.
 * @param xFlags Flags for the receive operation (currently unused).
 */
static int32_t dsTCPRecv( dsSocket_t xSocket, void * pvBuffer, size_t uxBufferLength, BaseType_t xFlags )
{
    #if (DS_PLATFORM == ESP32)
    int lResult = recv(xSocket, pvBuffer, uxBufferLength, 0);

    if (lResult == 0)
    {
        return -1;      // recv() returns 0 when the client has closed the connection
    }
    if ((lResult < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)))
    {
        return 0;       // SO_RCVTIMEO expired
    }
    return (int32_t)lResult;
    #else
    /* FreeRTOS_recv() returns 0 when its receive timeout expires. */
    return (int32_t)FreeRTOS_recv(xSocket, pvBuffer, uxBufferLength, 0);
    #endif
}

/**
 * @brief Sends all the bytes of a buffer over a TCP socket.
 *
 * A send can take only part of the data (for example when its timeout expires
 * while the TX buffer is full). The rest is then sent with more sends. A partial
 * block would misalign all later replies of the connection for the client.
 *
 * @return The number of bytes sent (uxDataLength), or -1 when a send fails or
 *         takes no data (the client is lost or the connection is closed).
 */
static int32_t dsTCPSendAll( dsSocket_t xSocket, const uint8_t * pucBuffer, size_t uxDataLength )
{
    size_t uxSent = 0U;
    int32_t lResult;

    while (uxSent < uxDataLength)
    {
        lResult = dsTCPSend(xSocket, &pucBuffer[uxSent], uxDataLength - uxSent, 0);
        if (lResult <= 0)
        {
            return -1;
        }
        uxSent += (size_t)lResult;
    }
    return (int32_t)uxSent;
}

/**
 * @brief Sends data over a TCP socket.
 *
 * This function sends data over a TCP socket using the FreeRTOS_send function.
 * It is designed to be used with FreeRTOS sockets and handles the sending of
 * data buffers.
 *
 * @param xSocket The socket to which data will be sent.
 * @param pvBuffer Pointer to the data buffer to be sent.
 * @param uxDataLength The length of the data buffer in bytes.
 * @param xFlags Flags for the send operation (currently unused).
 * @return The number of bytes sent, or -1 on error.
 */
static int32_t dsTCPSend( dsSocket_t xSocket, const void * pvBuffer, size_t uxDataLength, BaseType_t xFlags )
{
    #if (DS_PLATFORM == ESP32)
    return (int32_t)send(xSocket, pvBuffer, uxDataLength, 0);
    #else
    return (int32_t)FreeRTOS_send(xSocket, pvBuffer, uxDataLength, 0);
    #endif
}
