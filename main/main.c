/**
 * ═════════════════════════════════════════════════════════════════
 *  RTOS 进阶 01：中断管理 + 任务通信专项训练
 *
 *  硬件：ESP32-S3, GPIO2=LED, GPIO0=BOOT按钮, GPIO48=WS2812
 *
 *  学习要点：
 *    1. ISR→Queue→Task   延迟处理（BOOT 按钮）
 *    2. ISR→TaskNotify   零拷贝通知（外部按钮）
 *    3. 软件消抖          30ms 状态机消抖
 *    4. 长短按识别        800ms 阈值
 *    5. 任务优先级        抢占实验
 *    6. volatile + spinlock   ISR 共享变量保护
 * ═════════════════════════════════════════════════════════════════
 *
 *  ┌──────────┐  ISR      ┌──────────┐  Queue   ┌──────────────┐
 *  │  GPIO0   │ ────────→ │ exti_isr │ ───────→ │ key_task     │
 *  │  (BOOT)  │  NegEdge  └──────────┘  evt_q   │ 消抖+长短按   │
 *  └──────────┘                                  └──────┬───────┘
 *                                                       │ color_t
 *  ┌──────────┐  ISR      ┌──────────┐ TaskNotify      ↓
 *  │  GPIO4   │ ────────→ │ ext4_isr │ ───────────┐  ┌──────────────┐
 *  │  (EXT)   │  NegEdge  └──────────┘             ├→ │ ext_key_task │
 *  └──────────┘                                    │  │ 警灯触发      │
 *                                                  │  └──────┬───────┘
 *  ┌──────────┐                                    │         │
 *  │ GPIO2    │ ← led_task (1Hz toggle)            │         │
 *  │ 心跳 LED │                                    │         │
 *  └──────────┘                                    ↓         ↓
 *                                             ┌──────────────────┐
 *                                             │ ws2812_task      │
 *                                             │ 颜色显示 + 警灯   │
 *                                             └──────────────────┘
 *  ┌──────────────┐
 *  │ monitor_task │  5s 打印系统状态
 *  └──────────────┘
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "LED.h"
#include "WS2812.h"

/* ════ 硬件定义 ════════════════════════════════════════════════ */
#define BTN_BOOT_GPIO   GPIO_NUM_0
#define BTN_EXT_GPIO    GPIO_NUM_4
#define DEBOUNCE_MS     30

/* ════ 颜色表 ══════════════════════════════════════════════════ */
static const ws2812_color_t COLOR_OFF    = {.red = 0,   .green = 0,   .blue = 0};
static const ws2812_color_t COLOR_RED    = {.red = 128, .green = 0,   .blue = 0};
static const ws2812_color_t COLOR_GREEN  = {.red = 0,   .green = 128, .blue = 0};
static const ws2812_color_t COLOR_BLUE   = {.red = 0,   .green = 0,   .blue = 128};
static const ws2812_color_t COLOR_BREATH = {.red = 64,  .green = 64,  .blue = 64};

static const ws2812_color_t s_color_table[] = {
    COLOR_OFF,    // 0: 灭
    COLOR_RED,    // 1: 红
    COLOR_GREEN,  // 2: 绿
    COLOR_BLUE,   // 3: 蓝
    COLOR_BREATH, // 4: 白
};
#define COLOR_COUNT (sizeof(s_color_table) / sizeof(s_color_table[0]))

/* ════ 全局变量 ════════════════════════════════════════════════ */
static QueueHandle_t s_evt_queue;       // ISR → key_task
static QueueHandle_t s_color_queue;     // key_task → ws2812_task
static QueueHandle_t s_police_queue;    // ext_key_task → ws2812_task
static TaskHandle_t  s_ext_key_task_handle;

// ISR 统计计数器（spinlock 保护）
static volatile uint32_t s_isr_boot_count = 0;
static volatile uint32_t s_isr_ext_count  = 0;
static portMUX_TYPE s_isr_spinlock = portMUX_INITIALIZER_UNLOCKED;

static uint8_t s_color_index = 0;       // 当前颜色索引

/* ════════════════════════════════════════════════════════════════
 *  Part 1：ISR 处理函数
 * ════════════════════════════════════════════════════════════════ */

/**
 * BOOT 按钮 ISR
 * 使用 ISR→Queue→Task 模式
 * 只做：统计 + 入队。消抖和识别在任务中完成。
 */
static void IRAM_ATTR boot_isr(void *arg)
{
    portENTER_CRITICAL_ISR(&s_isr_spinlock);
    s_isr_boot_count++;
    portEXIT_CRITICAL_ISR(&s_isr_spinlock);

    uint32_t gpio = (uint32_t)(uintptr_t)arg;
    BaseType_t wake = pdFALSE;
    xQueueSendFromISR(s_evt_queue, &gpio, &wake);
    if (wake == pdTRUE) portYIELD_FROM_ISR();
}

/**
 * 外部按钮 ISR
 * 使用 ISR→TaskNotify 模式
 * 零拷贝、零锁，适合一对一通知场景
 */
static void IRAM_ATTR ext_isr(void *arg)
{
    portENTER_CRITICAL_ISR(&s_isr_spinlock);
    s_isr_ext_count++;
    portEXIT_CRITICAL_ISR(&s_isr_spinlock);

    if (s_ext_key_task_handle) {
        BaseType_t wake = pdFALSE;
        vTaskNotifyGiveFromISR(s_ext_key_task_handle, &wake);
        if (wake == pdTRUE) portYIELD_FROM_ISR();
    }
}

/* ════════════════════════════════════════════════════════════════
 *  Part 2：GPIO 中断初始化
 * ════════════════════════════════════════════════════════════════ */

static void gpio_init_all(void)
{
    // BOOT 按钮：输入 + 上拉 + 下降沿中断
    gpio_config_t btn0 = {
        .intr_type    = GPIO_INTR_NEGEDGE,
        .mode         = GPIO_MODE_INPUT,
        .pin_bit_mask = (1ULL << BTN_BOOT_GPIO),
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&btn0);

    // 外部按钮
    gpio_config_t btn1 = {
        .intr_type    = GPIO_INTR_NEGEDGE,
        .mode         = GPIO_MODE_INPUT,
        .pin_bit_mask = (1ULL << BTN_EXT_GPIO),
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&btn1);

    gpio_install_isr_service(0);
    gpio_isr_handler_add(BTN_BOOT_GPIO, boot_isr, (void *)(uintptr_t)BTN_BOOT_GPIO);
    gpio_isr_handler_add(BTN_EXT_GPIO,  ext_isr,  (void *)(uintptr_t)BTN_EXT_GPIO);
    gpio_intr_enable(BTN_BOOT_GPIO);
    gpio_intr_enable(BTN_EXT_GPIO);

    printf("[GPIO] 中断初始化完成\n");
    printf("  BOOT: GPIO%d (ISR→Queue→Task)\n", BTN_BOOT_GPIO);
    printf("  EXT:  GPIO%d (ISR→TaskNotify)\n", BTN_EXT_GPIO);
}

/* ════════════════════════════════════════════════════════════════
 *  Part 3：任务函数
 * ════════════════════════════════════════════════════════════════ */

/**
 * led_task — GPIO2 心跳灯（1Hz 闪烁）
 *
 * 用 vTaskDelayUntil 实现精确周期，不受任务执行时间波动影响。
 * 这是 RTOS 定时任务的标准写法。
 */
static void led_task(void *arg)
{
    (void)arg;
    TickType_t last_wake = xTaskGetTickCount();
    while (1) {
        gpio_toggle(GPIO_NUM_2);
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(1000));
    }
}

/**
 * key_task — BOOT 按钮处理（ISR→Queue 路径）
 *
 * 在任务中完成消抖和长短按识别，ISR 只负责"标记事件"。
 * 这是 Deferred Interrupt Processing 的核心思想。
 */
static void key_task(void *arg)
{
    (void)arg;
    uint32_t gpio;
    printf("[KEY] 启动，等待 BOOT 按钮...\n");

    while (1) {
        if (xQueueReceive(s_evt_queue, &gpio, portMAX_DELAY) == pdTRUE) {

            /* ── 消抖：等 30ms 再读引脚 ── */
            vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
            if (gpio_get_level(BTN_BOOT_GPIO) != 0) continue; // 虚假信号

            /* ── 计时按压时长 ── */
            TickType_t press_start = xTaskGetTickCount();
            while (gpio_get_level(BTN_BOOT_GPIO) == 0) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            uint32_t duration = (xTaskGetTickCount() - press_start) * portTICK_PERIOD_MS;

            if (duration >= 800) {
                /* 长按 → 关灯 */
                xQueueOverwrite(s_color_queue, &COLOR_OFF);
                s_color_index = 0;
                printf("[BTN0 长按 %lums] → ⬛ 关闭\n", duration);
            } else {
                /* 短按 → 切换颜色 */
                s_color_index = (s_color_index + 1) % COLOR_COUNT;
                xQueueOverwrite(s_color_queue, &s_color_table[s_color_index]);
                printf("[BTN0 短按 %lums] → 颜色 #%u\n", duration, s_color_index);
            }
        }
    }
}

/**
 * ext_key_task — 外部按钮处理（ISR→TaskNotify 路径）
 *
 * TaskNotify 比队列更快：无内存拷贝、无锁竞争。
 * 但只适合"一对一"通知场景。
 */
static void ext_key_task(void *arg)
{
    (void)arg;
    s_ext_key_task_handle = xTaskGetCurrentTaskHandle();
    printf("[EXT] 启动（TaskNotify 模式），等待外部按钮...\n");

    while (1) {
        /* ulTaskNotifyTake：等待 ISR 发来的通知
         * - pdTRUE:   取出通知后清零计数
         * - portMAX_DELAY: 无限阻塞 */
        uint32_t notify_cnt = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (notify_cnt == 0) continue;

        /* 消抖确认 */
        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        if (gpio_get_level(BTN_EXT_GPIO) != 0) continue;

        while (gpio_get_level(BTN_EXT_GPIO) == 0)
            vTaskDelay(pdMS_TO_TICKS(10));

        /* 发送警灯指令 */
        int dummy = 1;
        xQueueOverwrite(s_police_queue, &dummy);
        printf("[BTN1 按下] ISR 通知=%lu → 🚨 警灯\n", notify_cnt);
    }
}

/**
 * ws2812_task — WS2812 颜色显示
 *
 * 接收两个队列的指令：
 * - s_color_queue：颜色切换（来自 key_task）
 * - s_police_queue：警灯闪烁（来自 ext_key_task）
 *
 * 用 xQueueReceive 的非阻塞模式（0 timeout）轮询两个队列，
 * 同时驱动警灯动画。
 */
static void ws2812_task(void *arg)
{
    (void)arg;
    ws2812_color_t color = COLOR_RED;

    ESP_ERROR_CHECK(ws2812_set_color(color));
    printf("[WS2812] 启动\n");

    while (1) {
        ws2812_color_t new_color;
        int police_trigger;

        /* 检查颜色队列（非阻塞） */
        if (xQueueReceive(s_color_queue, &new_color, 0) == pdTRUE) {
            color = new_color;
            ws2812_set_color(color);
            printf("[WS2812] 颜色更新: R=%u G=%u B=%u\n",
                   color.red, color.green, color.blue);
        }

        /* 检查警灯队列（非阻塞） */
        if (xQueueReceive(s_police_queue, &police_trigger, 0) == pdTRUE) {
            printf("[WS2812] 🚨 红蓝警灯 3 秒\n");
            for (int i = 0; i < 15; i++) {
                ws2812_color_t red  = {.red = 128, .green = 0,   .blue = 0};
                ws2812_color_t blue = {.red = 0,   .green = 0,   .blue = 128};
                ws2812_set_color(red);
                vTaskDelay(pdMS_TO_TICKS(100));
                ws2812_set_color(blue);
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            ws2812_set_color(color); // 恢复之前颜色
            printf("[WS2812] 警灯结束，恢复之前颜色\n");
        }

        vTaskDelay(pdMS_TO_TICKS(50)); // 50ms 轮询周期
    }
}

/**
 * monitor_task — 系统状态监控
 *
 * 每 5 秒打印 ISR 触发次数、任务剩余栈空间。
 * uxTaskGetStackHighWaterMark 返回任务栈还未使用的最小字节数，
 * 接近 0 说明需要增大栈大小。
 */
static void monitor_task(void *arg)
{
    (void)arg;
    printf("[MONITOR] 启动\n");
    // while(1){}
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));

        uint32_t sec = xTaskGetTickCount() * portTICK_PERIOD_MS / 1000;
        portENTER_CRITICAL(&s_isr_spinlock);
        uint32_t boot_cnt = s_isr_boot_count;
        uint32_t ext_cnt  = s_isr_ext_count;
        portEXIT_CRITICAL(&s_isr_spinlock);

        printf("\n══ 系统状态 [%lus] ══\n", sec);
        printf("  ISR(BOOT):%lu  ISR(EXT):%lu  Color:#%u\n",
               boot_cnt, ext_cnt, s_color_index);
        printf("  空闲堆: %lu bytes\n", esp_get_free_heap_size());
        printf("══════════════════════\n\n");
    }
    
}

/* ════════════════════════════════════════════════════════════════
 *  Part 4：应用入口
 * ════════════════════════════════════════════════════════════════ */

void app_main(void)
{
    printf("\n╔════════════════════════════════╗\n");
    printf("║  RTOS 进阶 01：中断管理      ║\n");
    printf("║  ISR→Queue vs ISR→TaskNotify ║\n");
    printf("╚════════════════════════════════╝\n\n");

    /* ── 硬件初始化 ── */
    led_init();
    ESP_ERROR_CHECK(ws2812_init());
    gpio_init_all();

    /* ── 创建队列 ── */
    s_evt_queue    = xQueueCreate(10, sizeof(uint32_t));
    s_color_queue  = xQueueCreate(1,  sizeof(ws2812_color_t));
    s_police_queue = xQueueCreate(1,  sizeof(int));
    assert(s_evt_queue && s_color_queue && s_police_queue);

    /* ── 创建任务（优先级 10 最高 → 1 最低） ── */
    // 10: WS2812 显示 — 需要快速响应以保持动画流畅
    xTaskCreate(ws2812_task,  "ws2812",  3072, NULL, 10, NULL);
    //  9: 外部按钮 — TaskNotify 路径
    xTaskCreate(ext_key_task, "ext_key", 2048, NULL, 9,  NULL);
    //  8: BOOT 按钮 — ISR→Queue 路径
    xTaskCreate(key_task,     "key",     2048, NULL, 8,  NULL);
    //  5: 心跳灯 — 低优先级，被抢占也没关系
    xTaskCreate(led_task,     "led",     2048, NULL, 5,  NULL);
    //  1: 监控 — 最低优先级
    xTaskCreate(monitor_task, "monitor", 4096, NULL, 11,  NULL);

    printf("\n══ 操作指南 ══\n");
    printf("  BOOT 短按 → WS2812 颜色切换: 灭→红→绿→蓝→白→灭\n");
    printf("  BOOT 长按 → 关闭 WS2812\n");
    printf("  外部按钮  → WS2812 红蓝警灯 3 秒\n");
    printf("  GPIO2     → 心跳灯 (1Hz)\n");
    printf("══════════════\n\n");
}
