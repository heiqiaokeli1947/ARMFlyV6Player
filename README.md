# 安富莱 STM32-V6 MP3 播放器

本目录是独立的 F429 工程。用 Keil MDK 和 ARM Compiler 5 打开 USER/AudioPlayer.uvprojx。J-Link 烧录时选择 STM32F429BI 和 SWD。

- 深色目标 Armfly V6 MP3 Player，输出 OBJ/V6_MP3_Player.hex。
- 浅色目标 Armfly V6 MP3 Player Light，输出 OBJ-Light/V6_MP3_Player_Light.hex。

## 硬件与显示

- STM32F429BIT6，首次稳定验证采用 168 MHz，SDIO 参考时钟 48 MHz。
- FMC Bank 1 使用 16 MiB、32 位 SDRAM，基址 0xC0000000。两个 RGB565 帧缓冲分别从 0xC0000000 与 0xC0100000 开始，播放器分配池从 0xC0200000 起，共 1280 KiB，随后为分配表。LVGL 堆从 0xC0400000 起。
- LTDC 800×480，从原机寄存器确认总时序 916×502；像素时钟 30 MHz，理论面板扫描约 65.2 Hz。LVGL 8.4 使用 direct mode 和整帧双缓冲，最后一段 flush 在垂直消隐重载完成后交回旧前缓冲。
- RGB 数据与同步引脚使用中速输出档位。实板花屏时前缓冲正常，LTDC 错误计数为零。通过 SWD 仅切换 PI12–PI15、PJ0–PJ15、PK0–PK7 的输出档位，实体屏随即恢复。
- LVGL 的矩形、拷贝及合适的混合由 DMA2D 加速。频谱循环画布将归属和强度拆成两个字节平面，强度经 DMA2D CLUT 转为 RGB565。CPU 负责 FFT 和曲线几何，保留 600 个频带和 180 帧历史。每帧沿时间轴右移 1 像素，每两帧向上移动 1 像素，单帧最大高度为 250 像素，色阶范围为相对 −80 至 −10 dB。图例根据实际采样时间显示新旧帧之间的时长。
- 实板触摸探测到 GT811，版本寄存器读回 0x2010。触摸和 Codec 共用 PB6/PB9 I²C 总线，任务通过互斥量串行访问。
- WM8978 由 SAI1-B 传 PCM，板端使用 DMA2 Stream 5 / Channel 0 双缓冲。SDIO 使用 DMA2 Stream 3。PCM 和扇区中转缓冲放普通 SRAM。

## 播放页和曲库

- 播放页显示封面、五行同步歌词、播放进度、音量和播放模式。点击封面在旋转唱片和等比例原图之间切换。模式按钮依次切换顺序、随机和单曲循环。
- MP3 拖动进度支持 CBR 和带 Xing/Info 定位表的 VBR。缺少定位表时按音频字节比例估算位置，复杂的 VBR 文件可能存在明显误差。
- 曲库索引使用 SDRAM 0xC0E00000 至 0xC1000000。文件名按实际长度存储为 UTF-16，目录分批扫描。每页最多 128 首，滚动复用 10 个 LVGL 列表行。当前扫描 MUSIC 的直属文件。如果没有 MUSIC，则扫描根目录。
- 频谱纵轴标出相对功率，底部色标范围可独立调整。

## SD 资源和调试

FAT32 的 MUSIC 目录放 MP3、同名 JPEG 和同名 UTF-8 LRC。MUSIC 不存在时扫描根目录。LYRICS.FNT 放卡根目录，使用与 F407 播放器同格式的字库。开机最多把 9 MiB 字库顺序读入从 0xC0500000 起的专用 SDRAM，超出容量或加载失败时使用原有字形缓存。点击播放先启动音频 DMA，封面由独立任务解码，歌词在播放页加载并显示五行。

用 64 位 Python 在项目根目录运行 python tools/capture_screen.py v6.bmp，工具默认读取 OBJ/V6_MP3_Player.map。截图由已提交的 LTDC 前缓冲读出。截图暂停界面刷新，播放继续运行。动态撕裂及模拟音质以现场观看、试听为准。

backup/V6-original-flash.bin 是本机在改写前通过 J-Link 读取的 2 MiB 固件备份，地址从 0x08000000 开始。SHA256 为 54954E516E373AB7D63896816166AC8635A561E0D944E9248E4E9EF084BA11F2。备份是这块板的初始实读内容。

## 初轮测试

原机显示时序和新固件主动区均读回为 800×480。SD 识别一首歌，44.1 kHz PCM 的 SAI DMA 全速输出。频谱 DMA2D 加速后短测约 26.8 FPS，音频欠载、SDIO 回退、LTDC FIFO 欠载及 DMA2D 频谱转换错误均为 0。约 2,399 个前缓冲彩色频谱像素与软件调色板逐像素相符。左右滑通过输入队列注入验证。

播放计时到 206 秒时，实时读取确认仍在播放，音频欠载、SDIO 回退、LTDC FIFO 欠载、LTDC 传输错误、SAI DMA 错误和频谱 DMA2D 错误均为 0。
