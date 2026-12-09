#include "../../include/pit.h"
#include "../../include/io.h"
#include "../../include/cpu.h"

#define PIT_CHANNEL0   0x40
#define PIT_COMMAND    0x43
#define PIT_FREQUENCY  1193182

volatile uint32_t timer_ticks = 0;

/* PIT input clocks per interrupt. */
static uint32_t divisor = PIT_FREQUENCY / PIT_HZ;

/* Elapsed time in PIT clocks x 1000 not yet counted as a millisecond. */
static uint32_t clock_rest;
static volatile uint32_t uptime_ms;
static volatile uint32_t uptime_seconds;
static uint32_t ms_in_second;

void pit_init(uint32_t frequency)
{
    /* Rounded, for the frequency closest to the one asked for. */
    divisor = (PIT_FREQUENCY + frequency / 2) / frequency;

    // Command Byte
    outb(PIT_COMMAND, 0x36);

    // Divisor (Low Byte → High Byte)
    outb(PIT_CHANNEL0, divisor & 0xFF);
    outb(PIT_CHANNEL0, (divisor >> 8) & 0xFF);
}

void pit_tick(void)
{
    timer_ticks++;

    /* One millisecond is 1193.182 PIT clocks: keep the remainder exactly. */
    clock_rest += divisor * 1000;

    while (clock_rest >= PIT_FREQUENCY)
    {
        clock_rest -= PIT_FREQUENCY;
        uptime_ms++;

        if (++ms_in_second == 1000)
        {
            ms_in_second = 0;
            uptime_seconds++;
        }
    }
}

uint32_t pit_get_ticks(void)
{
    return timer_ticks;
}

uint32_t pit_uptime_ms(void)
{
    return uptime_ms;
}

uint32_t pit_uptime_seconds(void)
{
    return uptime_seconds;
}

void pit_uptime_split(uint32_t *seconds, uint32_t *millis)
{
    uint32_t flags = irq_save();

    *seconds = uptime_seconds;
    *millis = ms_in_second;

    irq_restore(flags);
}
