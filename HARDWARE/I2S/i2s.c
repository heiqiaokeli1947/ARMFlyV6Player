#include "i2s.h"

void (*i2s_tx_callback)(void);
volatile uint32_t v6_sai_irq, v6_sai_errors, v6_sai_rate;

void I2S2_Init(u16 standard, u16 mode, u16 polarity, u16 format)
{
    GPIO_InitTypeDef gpio;
    int pin;
    (void)standard;
    (void)mode;
    (void)polarity;
    (void)format;
    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOF | RCC_AHB1Periph_DMA2, ENABLE);
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_SAI1, ENABLE);
    for (pin = 6; pin <= 9; pin++) GPIO_PinAFConfig(GPIOF, pin, GPIO_AF_SAI1);
    GPIO_StructInit(&gpio);
    gpio.GPIO_Pin = GPIO_Pin_6 | GPIO_Pin_7 | GPIO_Pin_8 | GPIO_Pin_9;
    gpio.GPIO_Mode = GPIO_Mode_AF;
    gpio.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_Init(GPIOF, &gpio);
}

u8 I2S2_SampleRate_Set(u32 rate)
{
    SAI_InitTypeDef sai;
    SAI_FrameInitTypeDef frame;
    SAI_SlotInitTypeDef slot;
    unsigned n, q, div;
    unsigned timeout = 1000000;
    if (!rate) return 1;
    if (rate == 44100 || rate == 22050 || rate == 11025) {
        n = 271; q = 6;
        div = 88200 / rate;
    } else if (rate == 48000 || rate == 32000 || rate == 24000 ||
               rate == 16000 || rate == 12000 || rate == 8000) {
        n = 344; q = 7;
        div = 96000 / rate;
    } else {
        return 1;
    }
    RCC_PLLI2SCmd(DISABLE);
    while (RCC_GetFlagStatus(RCC_FLAG_PLLI2SRDY) != RESET && --timeout) {}
    if (!timeout) return 1;
    RCC_PLLI2SConfig(n, q, 4);
    RCC_SAIPLLI2SClkDivConfig(1);
    RCC_SAIBlockBCLKConfig(RCC_SAIBCLKSource_PLLI2S);
    RCC_PLLI2SCmd(ENABLE);
    timeout = 1000000;
    while (RCC_GetFlagStatus(RCC_FLAG_PLLI2SRDY) == RESET && --timeout) {}
    if (!timeout) return 1;
    SAI_StructInit(&sai);
    sai.SAI_AudioMode = SAI_Mode_MasterTx;
    sai.SAI_DataSize = SAI_DataSize_16b;
    sai.SAI_MasterDivider = div;
    sai.SAI_ClockStrobing = SAI_ClockStrobing_RisingEdge;
    sai.SAI_OUTDRIV = SAI_OutputDrive_Enabled;
    sai.SAI_FIFOThreshold = SAI_FIFOThreshold_1QuarterFull;
    SAI_Init(SAI1_Block_B, &sai);
    SAI_FrameStructInit(&frame);
    frame.SAI_FrameLength = 32;
    frame.SAI_ActiveFrameLength = 16;
    frame.SAI_FSDefinition = I2S_FS_ChannelIdentification;
    frame.SAI_FSPolarity = SAI_FS_ActiveLow;
    frame.SAI_FSOffset = SAI_FS_BeforeFirstBit;
    SAI_FrameInit(SAI1_Block_B, &frame);
    SAI_SlotStructInit(&slot);
    slot.SAI_SlotSize = SAI_SlotSize_DataSize;
    slot.SAI_SlotNumber = 2;
    slot.SAI_SlotActive = SAI_SlotActive_0 | SAI_SlotActive_1;
    SAI_SlotInit(SAI1_Block_B, &slot);
    v6_sai_rate = rate;
    return 0;
}

void I2S2_TX_DMA_Init(u8 *buf0, u8 *buf1, u16 num)
{
    DMA_InitTypeDef dma;
    DMA_DeInit(DMA2_Stream5);
    DMA_StructInit(&dma);
    dma.DMA_Channel = DMA_Channel_0;
    dma.DMA_PeripheralBaseAddr = (uint32_t)&SAI1_Block_B->DR;
    dma.DMA_Memory0BaseAddr = (uint32_t)buf0;
    dma.DMA_DIR = DMA_DIR_MemoryToPeripheral;
    dma.DMA_BufferSize = num;
    dma.DMA_MemoryInc = DMA_MemoryInc_Enable;
    dma.DMA_PeripheralDataSize = DMA_PeripheralDataSize_HalfWord;
    dma.DMA_MemoryDataSize = DMA_MemoryDataSize_HalfWord;
    dma.DMA_Mode = DMA_Mode_Circular;
    dma.DMA_Priority = DMA_Priority_VeryHigh;
    DMA_Init(DMA2_Stream5, &dma);
    DMA_DoubleBufferModeConfig(DMA2_Stream5, (uint32_t)buf1, DMA_Memory_0);
    DMA_DoubleBufferModeCmd(DMA2_Stream5, ENABLE);
    DMA_ITConfig(DMA2_Stream5, DMA_IT_TC | DMA_IT_TE, ENABLE);
    NVIC_SetPriority(DMA2_Stream5_IRQn, 6);
    NVIC_EnableIRQ(DMA2_Stream5_IRQn);
}

void DMA2_Stream5_IRQHandler(void)
{
    if (DMA_GetITStatus(DMA2_Stream5, DMA_IT_TEIF5) != RESET) {
        DMA_ClearITPendingBit(DMA2_Stream5, DMA_IT_TEIF5);
        v6_sai_errors++;
    }
    if (DMA_GetITStatus(DMA2_Stream5, DMA_IT_TCIF5) != RESET) {
        DMA_ClearITPendingBit(DMA2_Stream5, DMA_IT_TCIF5);
        v6_sai_irq++;
        if (i2s_tx_callback) i2s_tx_callback();
    }
}

void I2S_Play_Start(void)
{
    SAI_ClearFlag(SAI1_Block_B, SAI_FLAG_OVRUDR);
    DMA_Cmd(DMA2_Stream5, ENABLE);
    SAI_DMACmd(SAI1_Block_B, ENABLE);
    SAI_Cmd(SAI1_Block_B, ENABLE);
}

void I2S_Play_Stop(void)
{
    if (!(RCC->APB2ENR & RCC_APB2Periph_SAI1)) return;
    SAI_DMACmd(SAI1_Block_B, DISABLE);
    SAI_Cmd(SAI1_Block_B, DISABLE);
    DMA_Cmd(DMA2_Stream5, DISABLE);
    while (DMA_GetCmdStatus(DMA2_Stream5) != DISABLE) {}
    DMA_ClearFlag(DMA2_Stream5, DMA_FLAG_TCIF5 | DMA_FLAG_TEIF5);
    NVIC_ClearPendingIRQ(DMA2_Stream5_IRQn);
}

