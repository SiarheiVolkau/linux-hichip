/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _DT_BINDINGS_CLOCK_HICHIP_HC16XX_H
#define _DT_BINDINGS_CLOCK_HICHIP_HC16XX_H

/*
 * Root clocks
 */
#define HC16XX_CLK_DUMMY              0

/*
 * PLL outputs
 */
#define HC16XX_CLK_MCPU_PLL           1
#define HC16XX_CLK_SCPU_PLL           2
#define HC16XX_CLK_DRAM_PLL           3
#define HC16XX_CLK_AUDIO_PLL          4

/*
 * Complex clocks
 */
#define HC16XX_CLK_MCPU               10
#define HC16XX_CLK_SCPU               11
#define HC16XX_CLK_SDMMC_CARD         12
#define HC16XX_CLK_AUDOUT_MCLK        13
#define HC16XX_CLK_AUDOUT_BCLK        14

/*
 * Gate clocks
 */
#define HC16XX_CLK_SB_27M             25
#define HC16XX_CLK_SB_108M            26
#define HC16XX_CLK_SB_1843K           27

#define HC16XX_CLK_SFSPI              28
#define HC16XX_CLK_SDMMC              29
#define HC16XX_CLK_NAND               30
#define HC16XX_CLK_DESCRAMBLE         31
#define HC16XX_CLK_TSG                32
#define HC16XX_CLK_DEMUX1             33
#define HC16XX_CLK_DEMUX2_CI          34
#define HC16XX_CLK_TS_SWITCH          35
#define HC16XX_CLK_ETH_MAC            36
#define HC16XX_CLK_SAR_ADC            37
#define HC16XX_CLK_VDEC               38
#define HC16XX_CLK_DDR_PHY_APB        39
#define HC16XX_CLK_DFI                40
#define HC16XX_CLK_UART0              41
#define HC16XX_CLK_UART1              42
#define HC16XX_CLK_I2C0               43
#define HC16XX_CLK_HDMI_TX_PHY        44
#define HC16XX_CLK_WATCHDOG           45
#define HC16XX_CLK_TIMER              46
#define HC16XX_CLK_I2C1               47
#define HC16XX_CLK_I2C2               48
#define HC16XX_CLK_I2C3               49
#define HC16XX_CLK_SB_APB             50

#define HC16XX_CLK_VOU_HD             51
#define HC16XX_CLK_VE                 52
#define HC16XX_CLK_DE                 53
#define HC16XX_CLK_TVENC_SD           54
#define HC16XX_CLK_GE                 55
#define HC16XX_CLK_TVENC_HD           56
#define HC16XX_CLK_VIN                57
#define HC16XX_CLK_DE_HDMI            58
#define HC16XX_CLK_VDAC1              59
#define HC16XX_CLK_VDAC2              60
#define HC16XX_CLK_VDAC3              61
#define HC16XX_CLK_UART23             62
#define HC16XX_CLK_SGDMA1             63
#define HC16XX_CLK_SGDMA2             64
#define HC16XX_CLK_HDMI_TX            65
#define HC16XX_CLK_AUDIO              66
#define HC16XX_CLK_SPI                67
#define HC16XX_CLK_DVI                68
#define HC16XX_CLK_VOU_HD_EXT         69
#define HC16XX_CLK_SPO                70
#define HC16XX_CLK_DDP_SPO            71
#define HC16XX_CLK_TSDMA              72
#define HC16XX_CLK_JENC               73
#define HC16XX_CLK_USB0               74
#define HC16XX_CLK_USB1               75
#define HC16XX_CLK_HDMI_TX_PHY_SYS    76
#define HC16XX_CLK_MIPI               77
#define HC16XX_CLK_BOOTROM            78
#define HC16XX_CLK_TVDEC              79

#define HC16XX_CLK_DE4K_HDMI          80
#define HC16XX_CLK_DE4K_EXTO          81
#define HC16XX_CLK_DE4K               82
#define HC16XX_CLK_DE4K_DVI           83
#define HC16XX_CLK_DE4K_VIN           84
#define HC16XX_CLK_DE4K_VOU_HD        85
#define HC16XX_CLK_LVDS_CH1           86
#define HC16XX_CLK_LVDS               87
#define HC16XX_CLK_VID_HDMI           88
#define HC16XX_CLK_VID_CVBS           89
#define HC16XX_CLK_HDMIRX             90
#define HC16XX_CLK_HDMIRX_IAUD        91
#define HC16XX_CLK_RGB                92
#define HC16XX_CLK_PQ                 93
#define HC16XX_CLK_AUDIN_BCLK_P1      94
#define HC16XX_CLK_SPDIF_IN_P1        95
#define HC16XX_CLK_AUDOUT_MCLK_P0     96
#define HC16XX_CLK_SPDIF_OUT_P0       97
#define HC16XX_CLK_AUDOUT_BCLK_P0     98
#define HC16XX_CLK_AUDOUT_BCLK_P1     99
#define HC16XX_CLK_AUDOUT_BCLK_P2    100
#define HC16XX_CLK_HDMI_SPDIF_P0     101
#define HC16XX_CLK_HDMI_SPDIF_P1     102
#define HC16XX_CLK_HDMI_F128_LR      103
#define HC16XX_CLK_PCMO_BCLK         104

#define HC16XX_CLK_NR_CLKS           105

#endif
