/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Minimal freestanding runtime for the OpenNPU microkernel: memory helpers,
 * MIB21-gated UART console, formatter and time base.
 */
#include <stdarg.h>
#include "npu_internal.h"

static uint32_t g_cpu_mhz = NPU_DEFAULT_CPU_MHZ;

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = (uint8_t *)dst;

    while (n--)
        *d++ = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n--)
        *d++ = *s++;
    return dst;
}

size_t strlen(const char *s)
{
    const char *p = s;

    while (*p)
        p++;
    return (size_t)(p - s);
}

int npu_uart_muted(void)
{
    return npu_mmio_r32(AIROHA_NPU_MBOX_BASE +
                        AIROHA_NPU_MIB_REG(AIROHA_NPU_MIB_UART_MUTE)) != 0u;
}

void npu_putc_raw(char c)
{
    uint32_t spins = 200000u;
    uintptr_t uart = AIROHA_UART0_BASE;

    if (npu_uart_muted())
        return;
    while ((npu_mmio_r32(uart + 0x14u) & (1u << 5)) == 0u) {
        if (--spins == 0u)
            return;
    }
    npu_mmio_w32(uart + 0x00u, (uint32_t)(uint8_t)c);
}

static void uart_str(const char *s)
{
    while (*s)
        npu_putc_raw(*s++);
}

static void uart_uint(uint32_t v, uint32_t base, int upper, int width, int zero)
{
    char buf[12];
    int n = 0;

    if (v == 0u)
        buf[n++] = '0';
    while (v) {
        uint32_t d = v % base;

        buf[n++] = (char)(d < 10u ? '0' + d :
                          (upper ? 'A' : 'a') + (d - 10u));
        v /= base;
    }
    while (n < width) {
        npu_putc_raw(zero ? '0' : ' ');
        width--;
    }
    while (n > 0)
        npu_putc_raw(buf[--n]);
}

int npu_printf(const char *fmt, ...)
{
    va_list ap;
    int count = 0;

    if (!fmt || npu_uart_muted())
        return 0;
    va_start(ap, fmt);
    while (*fmt) {
        if (*fmt != '%') {
            if (*fmt == '\n')
                npu_putc_raw('\r');
            npu_putc_raw(*fmt++);
            count++;
            continue;
        }
        fmt++;
        if (*fmt == '%') {
            npu_putc_raw('%');
            fmt++;
            count++;
            continue;
        }
        {
            int zero = 0;
            int width = 0;
            int upper = 0;
            char c;

            if (*fmt == '0') {
                zero = 1;
                fmt++;
            }
            while (*fmt >= '0' && *fmt <= '9') {
                width = width * 10 + (*fmt - '0');
                fmt++;
            }
            if (*fmt == 'l')
                fmt++;
            if (*fmt == 'l')
                fmt++;
            c = *fmt++;
            switch (c) {
            case 's': {
                const char *s = va_arg(ap, const char *);

                uart_str(s ? s : "(null)");
                count++;
                break;
            }
            case 'c':
                npu_putc_raw((char)va_arg(ap, int));
                count++;
                break;
            case 'u':
                uart_uint(va_arg(ap, uint32_t), 10u, 0, width, zero);
                count++;
                break;
            case 'd': {
                int32_t v = va_arg(ap, int32_t);

                if (v < 0) {
                    npu_putc_raw('-');
                    uart_uint((uint32_t)(-v), 10u, 0, width, zero);
                } else {
                    uart_uint((uint32_t)v, 10u, 0, width, zero);
                }
                count++;
                break;
            }
            case 'x':
                uart_uint(va_arg(ap, uint32_t), 16u, upper, width, zero);
                count++;
                break;
            case 'X':
                upper = 1;
                uart_uint(va_arg(ap, uint32_t), 16u, upper, width, zero);
                count++;
                break;
            case 'p':
                uart_str("0x");
                uart_uint(va_arg(ap, uint32_t), 16u, 0, 8, 1);
                count++;
                break;
            default:
                npu_putc_raw('%');
                if (c)
                    npu_putc_raw(c);
                count++;
                break;
            }
        }
    }
    va_end(ap);
    return count;
}

uint32_t npu_cpu_mhz(void)
{
    return g_cpu_mhz ? g_cpu_mhz : NPU_DEFAULT_CPU_MHZ;
}

void npu_set_cpu_mhz(uint32_t mhz)
{
    if (mhz >= 10u && mhz <= 2000u)
        g_cpu_mhz = mhz;
}

uint32_t npu_now_us(void)
{
    return (uint32_t)(npu_rdmcycle64() / (uint64_t)npu_cpu_mhz());
}
