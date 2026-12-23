/* Mock of FreeRTOS_IP.h for the host unit test: the address layout of FreeRTOS+TCP V4. */
#ifndef MOCK_FREERTOS_IP_H
#define MOCK_FREERTOS_IP_H
#include <stdint.h>
struct freertos_sockaddr
{
    uint8_t  sin_len;
    uint8_t  sin_family;
    uint16_t sin_port;
    struct { uint32_t ulIP_IPv4; } sin_address;
};
#endif
