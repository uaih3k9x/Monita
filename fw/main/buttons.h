// 硬件按键：BOOT(GPIO0) + PWR(AXP2101 PEK)。主循环每拍 poll，边沿→clicks 累加。
#pragma once
#include <stdint.h>

extern volatile int     g_boot_clicks;   // BOOT 短按累计（下降沿计数）
extern volatile int     g_pwr_clicks;    // PWR 短按累计（PEK 0x49 bit3）
extern volatile int     g_boot_level;    // BOOT 当前电平（测试页显示用）
extern volatile uint8_t g_pek_now[3];    // PEK IRQ 现值 0x48/49/4A（测试页）
extern volatile uint8_t g_pek_seen[3];   // PEK IRQ 累积 seen（测试页）

void buttons_init(void);   // 配 GPIO0 输入上拉 + 开 AXP IRQ（需先 power_init）
void buttons_poll(void);   // 主循环每拍调：读两键，边沿→clicks++
