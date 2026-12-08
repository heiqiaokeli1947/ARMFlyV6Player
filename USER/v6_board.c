#include "v6_board.h"
#include "media_ui.h"
#include "myiic.h"
#include "delay.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include <string.h>

#include "v6_lcd_pins.inc"

static lv_disp_drv_t *volatile pending_drv;
static lv_color_t *volatile front = V6_FB1, *volatile pending_frame;
static StaticSemaphore_t iic_storage;
static SemaphoreHandle_t iic_mutex;
static uint8_t touch_address;
static uint16_t touch_reg;
volatile uint32_t v6_touch_probe, v6_touch_configured;
volatile uint32_t v6_touch_polls, v6_touch_errors, v6_touch_raw;
volatile uint32_t v6_frames, v6_fifo_underruns, v6_ltdc_errors, v6_codec_result;
volatile uint32_t v6_sdram_result, v6_touch_id, v6_touch_xmax, v6_touch_ymax, v6_touch_samples;

int v6_sdram_check(void)
{
    volatile uint32_t *mem = (volatile uint32_t *)0xc0000000u;
    uint32_t i;
    for (i = 0; i < 8; i++) mem[i * (2u * 1024 * 1024 / 4)] = 0xa55ad000u ^ i;
    for (i = 0; i < 8; i++)
        if (mem[i * (2u * 1024 * 1024 / 4)] != (0xa55ad000u ^ i)) return 0;
    v6_sdram_result = 1;
    return 1;
}

void v6_display_init(void)
{
    LTDC_InitTypeDef timing;
    LTDC_Layer_InitTypeDef layer;
    GPIO_InitTypeDef pin;
    LCD429_AF_GPIOConfig();
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_LTDC, ENABLE);
    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_DMA2D | RCC_AHB1Periph_GPIOA, ENABLE);
    RCC_PLLSAIConfig(420, 4, 7);
    RCC_LTDCCLKDivConfig(RCC_PLLSAIDivR_Div2);
    RCC_PLLSAICmd(ENABLE);
    while (RCC_GetFlagStatus(RCC_FLAG_PLLSAIRDY) == RESET) {}
    memset(V6_FB0, 0, PLAYER_UI_WIDTH * PLAYER_UI_HEIGHT * 2);
    memset(V6_FB1, 0, PLAYER_UI_WIDTH * PLAYER_UI_HEIGHT * 2);
    LTDC_StructInit(&timing);
    timing.LTDC_HSPolarity = LTDC_HSPolarity_AL;
    timing.LTDC_VSPolarity = LTDC_VSPolarity_AL;
    timing.LTDC_DEPolarity = LTDC_DEPolarity_AL;
    timing.LTDC_PCPolarity = LTDC_PCPolarity_IPC;
    /* Timing read from the running V6 factory firmware. */
    timing.LTDC_HorizontalSync = 95;
    timing.LTDC_VerticalSync = 1;
    timing.LTDC_AccumulatedHBP = 105;
    timing.LTDC_AccumulatedVBP = 11;
    timing.LTDC_AccumulatedActiveW = 905;
    timing.LTDC_AccumulatedActiveH = 491;
    timing.LTDC_TotalWidth = 915;
    timing.LTDC_TotalHeigh = 501;
    LTDC_Init(&timing);
    LTDC_LayerStructInit(&layer);
    layer.LTDC_HorizontalStart = 106;
    layer.LTDC_HorizontalStop = 905;
    layer.LTDC_VerticalStart = 12;
    layer.LTDC_VerticalStop = 491;
    layer.LTDC_PixelFormat = LTDC_Pixelformat_RGB565;
    layer.LTDC_ConstantAlpha = 255;
    layer.LTDC_BlendingFactor_1 = LTDC_BlendingFactor1_CA;
    layer.LTDC_BlendingFactor_2 = LTDC_BlendingFactor2_CA;
    layer.LTDC_CFBStartAdress = (uint32_t)front;
    layer.LTDC_CFBLineLength = PLAYER_UI_WIDTH * 2 + 3;
    layer.LTDC_CFBPitch = PLAYER_UI_WIDTH * 2;
    layer.LTDC_CFBLineNumber = PLAYER_UI_HEIGHT;
    LTDC_LayerInit(LTDC_Layer1, &layer);
    LTDC_LayerCmd(LTDC_Layer1, ENABLE);
    LTDC_ReloadConfig(LTDC_IMReload);
    LTDC_ClearITPendingBit(LTDC_IT_RR | LTDC_IT_FU | LTDC_IT_TERR);
    LTDC_ITConfig(LTDC_IT_RR | LTDC_IT_FU | LTDC_IT_TERR, ENABLE);
    NVIC_SetPriority(LTDC_IRQn, 7);
    NVIC_SetPriority(LTDC_ER_IRQn, 7);
    NVIC_EnableIRQ(LTDC_IRQn);
    NVIC_EnableIRQ(LTDC_ER_IRQn);
    LTDC_Cmd(ENABLE);
    GPIO_StructInit(&pin);
    pin.GPIO_Pin = GPIO_Pin_0;
    pin.GPIO_Mode = GPIO_Mode_OUT;
    GPIO_Init(GPIOA, &pin);
    GPIO_SetBits(GPIOA, GPIO_Pin_0);
}

void LTDC_IRQHandler(void)
{
    lv_disp_drv_t *drv;
    if (LTDC_GetITStatus(LTDC_IT_RR) == RESET) return;
    LTDC_ClearITPendingBit(LTDC_IT_RR);
    drv = pending_drv;
    if (drv) {
        front = pending_frame;
        pending_drv = NULL;
        v6_frames++;
        lv_disp_flush_ready(drv);
    }
}

void LTDC_ER_IRQHandler(void)
{
    if (LTDC_GetITStatus(LTDC_IT_FU) != RESET) {
        LTDC_ClearITPendingBit(LTDC_IT_FU);
        v6_fifo_underruns++;
    }
    if (LTDC_GetITStatus(LTDC_IT_TERR) != RESET) {
        LTDC_ClearITPendingBit(LTDC_IT_TERR);
        v6_ltdc_errors++;
    }
}

void v6_display_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels)
{
    (void)area;
    if (!lv_disp_flush_is_last(drv)) {
        lv_disp_flush_ready(drv);
        return;
    }
    pending_frame = pixels;
    pending_drv = drv;
    __DMB();
    LTDC_Layer1->CFBAR = (uint32_t)pixels;
    LTDC_ReloadConfig(LTDC_VBReload);
    /* LVGL 8.4 can copy synchronization regions before its draw wait. */
    while (pending_drv) v6_display_wait(drv);
}

void v6_display_wait(lv_disp_drv_t *drv)
{
    (void)drv;
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) vTaskDelay(1);
}

const lv_color_t *v6_front_buffer(void) { return front; }
uint32_t v6_panel_refresh_tenths(void)
{
    uint32_t pll = RCC->PLLSAICFGR;
    uint32_t m = RCC->PLLCFGR & 63u;
    uint32_t n = (pll >> 6) & 511u;
    uint32_t r = (pll >> 28) & 7u;
    uint32_t divider = 2u << ((RCC->DCKCFGR >> 16) & 3u);
    uint32_t total = LTDC->TWCR;
    uint32_t lines = (total & 2047u) + 1;
    uint32_t columns = ((total >> 16) & 4095u) + 1;
    uint64_t denominator = (uint64_t)m * r * divider * lines * columns;
    if (!denominator) return 0;
    return (uint32_t)(((uint64_t)HSE_VALUE * n * 10u + denominator / 2u) / denominator);
}


void v6_bus_lock(void)
{
    if (iic_mutex && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
        xSemaphoreTake(iic_mutex, portMAX_DELAY);
}

void v6_bus_unlock(void)
{
    if (iic_mutex && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
        xSemaphoreGive(iic_mutex);
}

static int touch_transfer(uint8_t address, uint16_t reg, uint8_t *data, int count, int wide)
{
    int i, ok = 0;
    IIC_Start();
    IIC_Send_Byte(address);
    if (IIC_Wait_Ack()) goto end;
    if (wide) {
        IIC_Send_Byte(reg >> 8);
        if (IIC_Wait_Ack()) goto end;
    }
    IIC_Send_Byte(reg);
    if (IIC_Wait_Ack()) goto end;
    if (count) {
        IIC_Start();
        IIC_Send_Byte(address | 1);
        if (IIC_Wait_Ack()) goto end;
        for (i = 0; i < count; i++) data[i] = IIC_Read_Byte(i + 1 < count);
    } else {
        IIC_Send_Byte(0);
        if (IIC_Wait_Ack()) goto end;
    }
    ok = 1;
end:
    IIC_Stop();
    return ok;
}

static int gt811_configure(uint8_t address)
{
    /* Armfly V6 factory GT811 panel settings, with 480x800 raw coordinates. */
    static const uint8_t config[] = {
        0x12, 0x10, 0x0e, 0x0c, 0x0a, 0x08, 0x06, 0x04, 0x02, 0x00, 0x05, 0x55,
        0x15, 0x55, 0x25, 0x55, 0x35, 0x55, 0x45, 0x55, 0x55, 0x55, 0x65, 0x55,
        0x75, 0x55, 0x85, 0x55, 0x95, 0x55, 0xa5, 0x55, 0xb5, 0x55, 0xc5, 0x55,
        0xd5, 0x55, 0xe5, 0x55, 0xf5, 0x55, 0x1b, 0x03, 0x00, 0x00, 0x00, 0x13,
        0x13, 0x13, 0x0f, 0x0f, 0x0a, 0x50, 0x30, 0x05, 0x03, 0x64, 0x05, 0xe0,
        0x01, 0x20, 0x03, 0x00, 0x00, 0x32, 0x2c, 0x34, 0x2e, 0x00, 0x00, 0x04,
        0x14, 0x22, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x14, 0xec, 0x01,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x30,
        0x25, 0x28, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    };
    unsigned i;
    int ok = 0;
    IIC_Start();
    IIC_Send_Byte(address);
    if (IIC_Wait_Ack()) goto end;
    IIC_Send_Byte(0x06);
    if (IIC_Wait_Ack()) goto end;
    IIC_Send_Byte(0xa2);
    if (IIC_Wait_Ack()) goto end;
    for (i = 0; i < sizeof config; i++) {
        IIC_Send_Byte(config[i]);
        if (IIC_Wait_Ack()) goto end;
    }
    ok = 1;
end:
    IIC_Stop();
    return ok;
}

void v6_touch_init(void)
{
    const uint8_t address[] = {0x28, 0xba, 0x6e};
    uint8_t id[4], size[4];
    unsigned i;
    iic_mutex = xSemaphoreCreateMutexStatic(&iic_storage);
    IIC_Init();
    for (i = 0; i < sizeof address; i++) {
        if (touch_transfer(address[i], 0x8140, id, 4, 1) && !memcmp(id, "911", 3)) {
            touch_address = address[i];
            touch_reg = 0x814e;
            v6_touch_id = 0x911;
            if (touch_transfer(touch_address, 0x8048, size, 4, 1)) {
                v6_touch_xmax = size[0] | (size[1] << 8);
                v6_touch_ymax = size[2] | (size[3] << 8);
            }
            return;
        }
    }
    for (i = 0; i < sizeof address; i++) {
        if (touch_transfer(address[i], 0x717, id, 2, 1)) {
            touch_address = address[i];
            touch_reg = 0x721;
            v6_touch_id = 0x811;
            v6_touch_configured = gt811_configure(touch_address);
            v6_touch_probe = (id[0] << 8) | id[1];
            v6_touch_xmax = 800;
            v6_touch_ymax = 480;
            return;
        }
    }
    if (touch_transfer(0x70, 0xa8, id, 1, 0)) {
        touch_address = 0x70;
        v6_touch_id = 0x5000u | id[0];
        return;
    }
    if (touch_transfer(0x82, 0, id, 2, 0)) v6_touch_probe = (id[0] << 8) | id[1];
}

int v6_touch_read(uint16_t *x, uint16_t *y)
{
    static int down;
    uint8_t data[9];
    if (!touch_address) return 0;
    v6_bus_lock();
    if (touch_reg == 0x721) {
        v6_touch_polls++;
        if (!touch_transfer(touch_address, touch_reg, data, 1, 1)) {
            v6_touch_errors++;
            down = 0;
        } else if (!(data[0] & 1u)) {
            down = 0;
        } else if (touch_transfer(touch_address, touch_reg + 1, data, 5, 1)) {
            uint16_t raw_x = (data[1] << 8) | data[2];
            uint16_t raw_y = (data[3] << 8) | data[4];
            v6_touch_raw = ((uint32_t)raw_x << 16) | raw_y;
            *x = raw_y < PLAYER_UI_WIDTH ? raw_y : PLAYER_UI_WIDTH - 1;
            *y = raw_x < PLAYER_UI_HEIGHT ? PLAYER_UI_HEIGHT - 1 - raw_x : 0;
            down = 1;
        } else {
            v6_touch_errors++;
            down = 0;
        }
    } else if (touch_reg) {
        if (touch_transfer(touch_address, touch_reg, data, sizeof data, 1) && (data[0] & 0x80)) {
            down = (data[0] & 15) != 0;
            if (down) {
                *x = data[2] | (data[3] << 8);
                *y = data[4] | (data[5] << 8);
            }
            touch_transfer(touch_address, touch_reg, NULL, 0, 1);
        }
    } else if (touch_transfer(touch_address, 2, data, 5, 0)) {
        down = (data[0] & 15) != 0;
        if (down) {
            *x = ((data[1] & 15) << 8) | data[2];
            *y = ((data[3] & 15) << 8) | data[4];
        }
    }
    v6_bus_unlock();
    if (down && *x < PLAYER_UI_WIDTH && *y < PLAYER_UI_HEIGHT) {
        v6_touch_samples++;
        return 1;
    }
    return 0;
}

