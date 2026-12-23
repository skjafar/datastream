/*
 * sim_board.c
 *
 * Board simulator for the PC: the stream core of dsStream.c with a real UDP
 * socket and a synthetic source (8 channels I32 at 48 kHz, in a small store).
 * Use it to test a stream client over a socket without a board:
 *
 *   make -C tests/host sim_board && tests/host/sim_board 2012 &
 *   python3 tools/test_stream.py 127.0.0.1 stream 1 --seconds 10 --require-clean
 *
 * Channel c of frame i has the value i * 8 + c - 100000 (as in test_stream.c).
 */

#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "dsStream.h"

#define RATE_HZ   48000u
#define RING      8192u

static int      g_sock;
static uint32_t g_mem[RING][8];
static uint64_t g_head;         /* index after the newest frame */

/* The store: the newest RING frames, by absolute index. */
static uint32_t sim_read(void *ctx, uint64_t index, void *dst, uint32_t max, uint64_t *first)
{
    uint64_t oldest = (g_head > RING) ? g_head - RING : 0;
    uint64_t start = (index > oldest) ? index : oldest;
    (void)ctx;
    if (start >= g_head) return 0;
    uint32_t n = (g_head - start > max) ? max : (uint32_t)(g_head - start);
    for (uint32_t k = 0; k < n; k++) memcpy((uint32_t *)dst + k * 8u, g_mem[(start + k) % RING], 32u);
    *first = start;
    return n;
}

static uint64_t sim_newest(void *ctx) { (void)ctx; return g_head; }
static ds_stream_channel_t g_ch[8] = {
    {"AIN0", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN1", "V", DS_ST_I32, 1e-5f, 0.0f},
    {"AIN2", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN3", "V", DS_ST_I32, 1e-5f, 0.0f},
    {"AIN4", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN5", "V", DS_ST_I32, 1e-5f, 0.0f},
    {"AIN6", "V", DS_ST_I32, 1e-5f, 0.0f}, {"AIN7", "V", DS_ST_I32, 1e-5f, 0.0f},
};
static ds_stream_source_t g_src = { 1, "SIM", 8, (float)RATE_HZ, g_ch, sim_read, sim_newest, NULL };

/* The core uses the FreeRTOS+TCP address layout (mock); convert to and from sockaddr_in. */
static void to_ds(const struct sockaddr_in *a, dsSockaddr_t *d)
{
    memset(d, 0, sizeof(*d));
    d->sin_port = a->sin_port;
    d->sin_address.ulIP_IPv4 = a->sin_addr.s_addr;
}

static int32_t sim_send(const dsSockaddr_t *addr, const void *buf, size_t len)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = addr->sin_port;
    a.sin_addr.s_addr = addr->sin_address.ulIP_IPv4;
    return (int32_t)sendto(g_sock, buf, len, MSG_DONTWAIT, (struct sockaddr *)&a, sizeof(a));
}

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

int main(int argc, char **argv)
{
    int port = (argc > 1) ? atoi(argv[1]) : 2012;
    struct sockaddr_in a;
    uint8_t rx[64], tx[DS_STREAM_MAX_PAYLOAD];
    uint64_t t0;

    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(g_sock, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        perror("bind");
        return 1;
    }
    dsStreamRegisterSource(&g_src);
    dsStreamCoreInit(sim_send);
    printf("sim_board: stream port %d, source 1 SIM, 8 x I32 at %u Hz\n", port, RATE_HZ);
    fflush(stdout);

    t0 = now_us();
    for (;;)
    {
        // The producer: the frames that are due by the clock.
        uint64_t due = (now_us() - t0) * RATE_HZ / 1000000u;
        for (; g_head < due; g_head++)
            for (int c = 0; c < 8; c++)
                g_mem[g_head % RING][c] = (uint32_t)((int32_t)(g_head * 8u + (uint64_t)c) - 100000);

        // The stream task: control requests, then the data.
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        ssize_t n;
        while ((n = recvfrom(g_sock, rx, sizeof(rx), MSG_DONTWAIT, (struct sockaddr *)&from, &fl)) > 0)
        {
            dsSockaddr_t f;
            to_ds(&from, &f);
            size_t len = dsStreamCoreControl(rx, (size_t)n, &f, tx, sizeof(tx), (uint32_t)((now_us() - t0) / 1000u));
            if (len > 0)
            {
                sendto(g_sock, tx, len, 0, (struct sockaddr *)&from, fl);
            }
            fl = sizeof(from);
        }
        while (dsStreamCorePoll((uint32_t)((now_us() - t0) / 1000u)))
        {
        }
        { struct timespec d = {0, 1000000}; nanosleep(&d, NULL); }
    }
}
