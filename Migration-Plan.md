# STM32F429 MP3 播放器迁移方案

## V6 实板识别与当前迁移目标

正确资料盘为 E:/BaiduNetdiskDownload/安富莱V6。D060-2（2021-01-03）主板原理图第 1、2、6 页分别标注 STM32F429BIT6、MT48LC4M32B2（16 MiB、32 位 SDRAM）和 WM8978。D065-2 为 800×480 RGB 显示模块资料。资料盘含 GT911 升级说明，实物触摸版本待确认。

J-Link 通过 1 MHz SWD 成功读取 VTref 3.364 V、DBGMCU_IDCODE 0x10076419（DEV_ID 0x419，STM32F42x/F43x 系列）和 Cortex-M4 CPUID 0x410FC241。芯片系列与 V6 原理图一致。此次只读连接测试未复位或烧录。

当前采用 F429、FMC SDRAM、LTDC RGB 和 DMA2D 的条件方案继续核对信号及屏参。下列 V5 核对结果仅保留为选错资料盘的历史记录。

## V5 资料盘核对记录

资料盘位于 D:/develop/资料/安富莱资料/STM32-V5开发板/V5光盘B_配套资料(4.22G)。D030-8 主板原理图、V2.0 用户手册及板厂 BSP 对照结果如下。此配置与此前提供的 F429 + SDRAM + WM8972 描述不一致，当前没有实板丝印或对应的 F429 改板原理图可核实。

| 项目 | V5 资料确认值 | 依据 |
| --- | --- | --- |
| 主控 | STM32F407IGT6，LQFP176，图纸注明可替换 STM32F417IGT6 | D030-8 第 1 页、V2.0 手册第 56 页 |
| 外存 | IS61WV102416BLL-10TL，2 MiB、16 位异步 SRAM，经 FSMC | D030-8 第 2 页 |
| Codec | WM8978，I²C 控制，BSP 用 I²S2 传输音频 | D030-8 第 6 页、手册第 72 页、bsp_wm8978.c |
| SD | SDIO 4 位。PC8–PC11 数据、PC12 时钟、PD2 命令 | D030-8 第 3 页 |
| 7 寸屏 | D082-3/-4 支持 800×480，屏板上的 RA8875 驱动面板 RGB；34P 板端支持 8080 或 SPI，实际装配模式待核对 | 手册第 57 页、D082-3/-4 屏板原理图 |
| 软件例程 | SPL 裸机 BSP、WM8978 录放、FatFs、FreeRTOS 与 STemWin 综合例程 | V5-108、V5-107a、V5-315，及已解包 V5-126 的 BSP |

## V5 / RA8875 实施路径

- 实板若为 D030-8 加 D082 屏，在独立项目里建立 V5 BSP。以 V5-126 已展开 BSP 为接口参考，优先复用 RA8875 的 16 位 8080 窗口写入，验证屏板跳线及显示质量后再定总线参数。BSP 的并口数据口为 0x6C000000，命令口通过 FSMC A18 区分。
- LVGL 8.4 采用 RGB565 分块缓冲与脏矩形 flush，频谱沿用增量绘制。先保持已验证的短区块刷新策略。RA8875 的 BTE 适合验证控制器内部填充和搬移；写入任意 LVGL 像素仍需实测主机接口。Live tearing 与 GRAM 读回分别验证。
- 移植原播放器的 Helix、音效、FreeRTOS、封面、歌词和频谱。音频与 SDIO 独立 bench，保留 I²S DMA 双缓冲和优先级设计。LVGL 显示端改接 RA8875 BSP，截图走 RA8875 GRAM 读回。
- 实物若确为 F429，需要该板的原理图和显示接法。F429 配 RA8875 仍用 RA8875 显示后端，DMA2D 可预处理内存像素；实际把 RGB 同步信号和数据线从 F429 直连面板时，才采用下节的 LTDC 扫屏。

独立目录用于新工程，原 F407 工程作为迁移参考。

## F429 / RGB 直连条件方案

| 子系统 | 核对资料 | 迁移动作 |
| --- | --- | --- |
| MCU 与时钟 | 芯片完整料号、HSE、原例程时钟树 | 复用正确的启动文件和器件头文件。首轮选板厂已验证的额定时钟，核对 SDIO、音频和 LTDC 时钟。 |
| 显示 | LCD 型号、RGB 并口或桥接接口、PCLK 极性、HSYNC、VSYNC、DE 和前后肩、背光 | RGB 直连时使用 LTDC。按面板手册与 BSP 配置时序，先跑彩条并测刷新率。 |
| SDRAM | 颗粒、容量、宽度、Bank、地址线、CAS、刷新周期 | 从板厂 FMC 初始化起步。先测试寻址、跨行和并发读写，再建立帧缓冲分区。 |
| 触摸 | 控制器、总线、IRQ、坐标方向 | 移植显示坐标映射，保留独立触摸任务，有中断时用中断唤醒。 |
| 音频 | Codec 丝印，控制引脚，MCLK/BCLK/LRCLK/DATA，输出和功放接线 | 以新板 Codec 驱动和例程校准采样率、字长、主从和静音时序。若确认 WM8972L，按 Wolfson 单声道 Codec 与实际输出线路验证播放能力，使用已测的下混和余量策略。 |
| SD 卡 | SDIO/SPI 接法、卡座检出、上拉与 DMA 映射 | 先跑 FAT32 只读例程，再恢复 FatFs 长文件名、曲库和资源加载。 |

重用 FreeRTOS 任务模型、Helix、EQ、Bass Boost、封面、歌词、字库和深浅色 LVGL 界面。保留 600 频带、88 帧固定斜投影和只平移的历史。I²S/SAI、Codec、SD、触摸、LCD、截图和内存分配走新 BSP。普通 SRAM 放音频 DMA 双缓冲和 SD 中转，CCM 放 CPU 专用 DSP 工作区和任务栈。SDRAM 放帧缓冲、画布、封面和字形。

STM32F429 额定核心主频上限为 180 MHz，图形收益主要来自 LTDC 和 DMA2D。首轮可使用 168 MHz 与可核验的 PLL48 配置，待 I/O 并发验证后再评估额定 180 MHz。最终以该板晶振、时钟树和 SDIO、音频、LTDC 的要求为准。 [ST RM0090](https://www.st.com/resource/zh/reference_manual/DM00031020-.pdf#page=155)

## LVGL 显示方案

1. 首版保留 LVGL 8.4。LTDC 采用一个 RGB565 图层，从 SDRAM front buffer 硬件扫描。每帧为 768,000 字节，两份至少约 1.46 MiB，建议先独立预留 2 MiB。面板若为 60 Hz，有效像素读取约 46.08 MB/s。实际需要同时满足消隐时序、SDRAM 刷新和 CPU/DMA2D 并发访问。 [ST AN4861](https://www.st.com/content/st_com/en/technical-documents/an4861-introduction-to-lcdtft-display-controller-ltdc-on-stm32-mcus-stmicroelectronics_asset/chunk-005-topic-an4861-creating-a-graphical-application-with-ltdc.html)
2. 用 LVGL 双整帧缓冲加 direct mode。LVGL 只画无效区域，最后一个 flush 请求 LTDC 在垂直消隐期切换帧地址。待重载完成并确认旧 front 已释放后，才将旧 front 交给下一轮渲染。回调要区分中间 flush 和最后一个 flush，避免提前交还仍在扫描的缓冲。
3. 用 DMA2D 加速矩形填充、图像和脏区拷贝、像素格式转换及合适的透明混合。LVGL v8.4 已有双缓冲脏区同步逻辑，确认其 buffer_copy 后端后只保留一处同步。DMA2D 提交集中在显示任务，明确每个操作的完成与错误处理，避免绘制和同步同时配置 DMA2D。
4. 频谱保留现有增量曲线合成，CPU 更新频谱历史并生成局部像素。通过 LVGL 自绘和频谱区域失效接入 back buffer，保证频谱、控件和帧缓冲交换一致。去掉 F407 专用的直接 LCD 写入路径。DMA2D 可协助最终拷贝和混合，FFT 与曲线几何仍由 Cortex-M4F 处理。
5. 调试截图从已提交的 front buffer 读取。先做编号彩条和移动测试条验证无撕裂，再跑音乐、频谱、曲库滑动和 EQ 的组合负载。重点记录 LTDC FIFO underrun、DMA2D 错误、帧提交时间、实际 FPS、音频欠载和 SDIO 回退。

## 验收顺序

1. 上电、串口、时钟、SDRAM 内存压力、RGB 彩条、背光、触摸。
2. SD 读卡、Codec 寄存器控制、固定 PCM 双缓冲输出，再测 MP3 和 44.1/48 kHz。
3. LVGL 五页与深浅主题、封面、歌词、均衡器和低音增强功能回归。
4. 打开双缓冲、VBlank 切换、DMA2D，并建立性能基线。组合负载以音频无欠载、LTDC 无 FIFO 欠载、无 DMA2D 错误、无可见撕裂为优先目标。频谱 20–30 FPS 与滑动 30 FPS 以上作为测试目标，实机结果取决于面板和 SDRAM 带宽。
