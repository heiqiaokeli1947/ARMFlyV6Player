#include "delay.h"
#include "FreeRTOS.h"
#include "task.h"

static uint32_t cycles_per_us;

void delay_init(u8 mhz)
{
    cycles_per_us = mhz;
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

void delay_us(u32 us)
{
    uint32_t start = DWT->CYCCNT;
    while (DWT->CYCCNT - start < us * cycles_per_us) {}
}

void delay_ms(u16 ms)
{
    if (ms && xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED && !__get_IPSR()) {
        vTaskDelay(pdMS_TO_TICKS(ms) + 1);
    } else {
        while (ms--) delay_us(1000);
    }
}
