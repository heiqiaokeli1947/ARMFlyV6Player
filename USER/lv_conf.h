#ifndef LV_CONF_H
#define LV_CONF_H
#define LV_COLOR_DEPTH 16
#define LV_USE_GPU_STM32_DMA2D 1
#define LV_GPU_DMA2D_CMSIS_INCLUDE "stm32f4xx.h"
#define LV_DISP_DEF_REFR_PERIOD 20
#define LV_INDEV_DEF_READ_PERIOD 10
#define LV_TICK_CUSTOM 1
#include "FreeRTOS.h"
#define LV_TICK_CUSTOM_INCLUDE "task.h"
#define LV_TICK_CUSTOM_SYS_TIME_EXPR (xTaskGetTickCount() * portTICK_PERIOD_MS)
/* Keep above the SDRAM application pool and its allocation table. */
#define LV_MEM_ADR 0xC0400000UL
#define LV_MEM_SIZE (80U * 1024U)
#define LV_FONT_MONTSERRAT_22 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_USE_LOG 0
#define LV_USE_SJPG 1
#define LV_USE_ASSERT_MALLOC 1
#define LV_USE_DEMO_WIDGETS 0
#endif
