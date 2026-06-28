#include "buttons.h"
#include "power.h"               // power_irq_enable / power_pek_read
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

volatile int     g_boot_clicks = 0;
volatile int     g_pwr_clicks  = 0;
volatile int     g_boot_level  = 1;
volatile uint8_t g_pek_now[3]  = {0};
volatile uint8_t g_pek_seen[3] = {0};

static bool       s_boot_prev  = false;     // 上一拍按下态
static TickType_t s_boot_cd    = 0;         // BOOT 防抖冷却

void buttons_init(void)
{
    gpio_config_t bc = { .pin_bit_mask = BIT64(0), .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&bc);
    power_irq_enable();         // 开 AXP IRQ 锁存 PEK + 清旧标志
}

void buttons_poll(void)
{
    // BOOT(GPIO0)：按下=0，下降沿计一次（200ms 防抖去抖动）
    int lvl = gpio_get_level(0);
    g_boot_level = lvl;
    bool pressed = (lvl == 0);
    TickType_t now = xTaskGetTickCount();
    if (pressed && !s_boot_prev && (int32_t)(now - s_boot_cd) > 0) {
        g_boot_clicks++;
        s_boot_cd = now + pdMS_TO_TICKS(200);
    }
    s_boot_prev = pressed;

    // PWR(PEK)：读 AXP 0x49，bit3=完整短按（硬件已去抖，一次按一标志）
    uint8_t r[3];
    power_pek_read(r);          // 读完写回清标志，下次按键可再锁存
    for (int i = 0; i < 3; i++) { g_pek_now[i] = r[i]; g_pek_seen[i] |= r[i]; }
    if (r[1] & 0x08) g_pwr_clicks++;
}
