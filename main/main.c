/**
 * ═════════════════════════════════════════════════════════════════
 *  RTOS 进阶 02：软件定时器专项训练
 *
 *  硬件：ESP32-S3, GPIO2=LED, GPIO0=BOOT, GPIO4=EXT, GPIO48=WS2812
 *
 *  新增学习要点：
 *    1. 软件定时器 vs 任务延时 — 两种"定时"方案的本质区别
 *    2. 定时器回调的限制 — 类似 ISR，不能阻塞、不能 printf
 *    3. 周期定时器（auto-reload） — 替代 vTaskDelayUntil
 *    4. 单次定时器（one-shot） — 消抖超时、看门狗超时
 *    5. 定时器→任务通信 — 回调中通过队列/通知传给任务
 *    6. 定时器生命周期 — 创建/启动/停止/删除/重置
 *
 *  程序架构（定时器部分）：
 *  ┌────────────────┐  回调中 xQueueSend    ┌──────────────┐
 *  │ heartbeat_timer│ ───────────────────→ │ ws2812_task  │
 *  │ (周期 1000ms)  │   (定时器→任务!)       │ (统一处理)    │
 *  └────────────────┘                      └──────────────┘
 *
 *  ┌────────────────┐  回调中 vTaskNotify   ┌──────────────┐
 *  │  debounce_timer│ ───────────────────→ │ key_task     │
 *  │ (单次 30ms)    │   (消抖超时通知)       │              │
 *  └────────────────┘                      └──────────────┘
 *
 *  ┌────────────────┐  回调中 xQueueSend    ┌──────────────┐
 *  │  idle_timer    │ ───────────────────→ │ ws2812_task  │
 *  │ (周期 10s)     │   (自动循环颜色)      │              │
 *  └────────────────┘                      └──────────────┘
 *
 *  同时保留了 led_task（vTaskDelayUntil 方式），便于对比。
 * ═════════════════════════════════════════════════════════════════
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/timers.h"        // ← 软件定时器 API
#include "driver/gpio.h"
#include "LED.h"
#include "WS2812.h"

/* ════ 硬件定义 ════════════════════════════════════════════════ */
#define BTN_BOOT_GPIO   GPIO_NUM_0
#define BTN_EXT_GPIO    GPIO_NUM_4
#define DEBOUNCE_MS     30
#define AUTO_IDLE_MS    10000           // 10 秒无操作自动循环颜色

/* ════ 颜色表（和上一课一样） ═════════════════════════════════ */
static const ws2812_color_t COLOR_OFF    = {.red = 0,   .green = 0,   .blue = 0};
static const ws2812_color_t COLOR_RED    = {.red = 128, .green = 0,   .blue = 0};
static const ws2812_color_t COLOR_GREEN  = {.red = 0,   .green = 128, .blue = 0};
static const ws2812_color_t COLOR_BLUE   = {.red = 0,   .green = 0,   .blue = 128};
static const ws2812_color_t COLOR_WHITE  = {.red = 64,  .green = 64,  .blue = 64};

static const ws2812_color_t s_color_table[] = {
    COLOR_OFF, COLOR_RED, COLOR_GREEN, COLOR_BLUE, COLOR_WHITE,
};
#define COLOR_COUNT (sizeof(s_color_table) / sizeof(s_color_table[0]))

/* ════ 指令类型 — 统一发往 ws2812_task ══════════════════════ */
typedef enum {
    CMD_COLOR_SWITCH = 0,    // 颜色切换（按按钮触发）
    CMD_POLICE_FLASH,        // 警灯闪烁
    CMD_AUTO_NEXT,           // 自动换色（空闲定时器触发）
    CMD_HEARTBEAT_TOGGLE,    // 心跳灯翻转（定时器触发）
} cmd_type_t;

typedef struct {
    cmd_type_t type;
    uint8_t    data;         // 颜色索引 / 其他参数
} led_cmd_t;

/* ════ 全局变量 ════════════════════════════════════════════════ */
static QueueHandle_t   s_evt_queue;
static QueueHandle_t   s_led_cmd_queue;     // 统一 LED 指令队列
static TaskHandle_t    s_ext_key_task_handle;
static TimerHandle_t   s_heartbeat_timer;   // ★ 周期定时器：心跳
static TimerHandle_t   s_idle_timer;        // ★ 周期定时器：自动换色
static TimerHandle_t   s_debounce_timer;    // ★ 单次定时器：消抖

static volatile uint32_t s_isr_boot_count = 0;
static volatile uint32_t s_isr_ext_count  = 0;
static volatile uint32_t s_timer_cb_count = 0;  // 定时器回调执行次数
static portMUX_TYPE s_spinlock = portMUX_INITIALIZER_UNLOCKED;

static uint8_t  s_color_index = 1;          // 当前颜色（1=红）

/* ════════════════════════════════════════════════════════════════
 *  Part 1：定时器回调函数
 *
 *  【定时器回调的黄金法则】
 *  1. 回调运行在"定时器服务任务"（Timer Service Task）的上下文中
 *  2. 不能阻塞！不能 vTaskDelay、不能拿 mutex、不能 printf！
 *  3. 只能用 FromISR 风格的 API 和任务通信
 *  4. 回调尽量短，和 ISR 的限制几乎一样
 *  5. 回调参数 xTimer 就是触发回调的定时器句柄
 * ════════════════════════════════════════════════════════════════ */

/**
 * 心跳定时器回调（周期模式，每 1000ms 触发一次）
 *
 * 【概念】用定时器替代 led_task——不需要额外任务栈，更省内存。
 *  缺点：回调中不能做任何复杂操作，只能发信号给任务。
 */
static void heartbeat_timer_cb(TimerHandle_t xTimer)
{
    (void)xTimer;
    s_timer_cb_count++;

    // 发心跳指令给 ws2812_task（通过队列）
    // 注意：这里用的是 xQueueSend，不是 xQueueSendFromISR！
    // 因为定时器回调在任务上下文中，不是 ISR 上下文
    led_cmd_t cmd = { .type = CMD_HEARTBEAT_TOGGLE, .data = 0 };
    xQueueSend(s_led_cmd_queue, &cmd, 0);  // timeout=0：非阻塞
}

/**
 * 空闲定时器回调（周期模式，10 秒无操作后自动换色）
 *
 * 【概念】每次按键后重置这个定时器，如果 10 秒没人碰按键，
 *  它就自动触发一次颜色切换。类似于"自动播放"功能。
 *  用 xTimerReset 从任何任务重置它。
 */
static void idle_timer_cb(TimerHandle_t xTimer)
{
    (void)xTimer;

    // 定时器回调中不能直接调 printf，用队列通知任务打印
    led_cmd_t cmd = { .type = CMD_AUTO_NEXT, .data = 0 };
    xQueueSend(s_led_cmd_queue, &cmd, 0);
}

/**
 * 消抖定时器回调（单次模式，30ms 后触发）
 *
 * 【概念】替代上一课 key_task 里的 vTaskDelay(30ms) 消抖等待。
 *  ISR 触发后 → 启动这个单次定时器 → 30ms 后回调通知 key_task：
 *  "30ms 到了，现在去读引脚确认是否是真实按压"
 *
 * 用 TaskNotify 通知 key_task，比队列更快。
 */
static TaskHandle_t s_key_task_handle = NULL;

static void debounce_timer_cb(TimerHandle_t xTimer)
{
    (void)xTimer;

    // TaskNotify：直接唤醒 key_task，通知它"消抖时间到了"
    if (s_key_task_handle) {
        BaseType_t wake = pdFALSE;
        vTaskNotifyGiveFromISR(s_key_task_handle, &wake);
        //             ↑ 虽然是任务上下文，但 xTimerCallback 也需要这个变体
        if (wake == pdTRUE) portYIELD_FROM_ISR();
    }
}

/* ════════════════════════════════════════════════════════════════
 *  Part 2：ISR 处理函数（和上一课相同）
 * ════════════════════════════════════════════════════════════════ */

static void IRAM_ATTR boot_isr(void *arg)
{
    portENTER_CRITICAL_ISR(&s_spinlock);
    s_isr_boot_count++;
    portEXIT_CRITICAL_ISR(&s_spinlock);

    uint32_t gpio = (uint32_t)(uintptr_t)arg;
    BaseType_t wake = pdFALSE;
    xQueueSendFromISR(s_evt_queue, &gpio, &wake);

    // ★ 每次按键重置空闲定时器（重新计时 10 秒）
    if (s_idle_timer) {
        xTimerResetFromISR(s_idle_timer, &wake);
    }
    // ★ 启动消抖定时器（单次 30ms）
    if (s_debounce_timer) {
        xTimerStartFromISR(s_debounce_timer, &wake);
    }

    if (wake == pdTRUE) portYIELD_FROM_ISR();
}

static void IRAM_ATTR ext_isr(void *arg)
{
    portENTER_CRITICAL_ISR(&s_spinlock);
    s_isr_ext_count++;
    portEXIT_CRITICAL_ISR(&s_spinlock);

    if (s_ext_key_task_handle) {
        BaseType_t wake = pdFALSE;
        vTaskNotifyGiveFromISR(s_ext_key_task_handle, &wake);

        if (s_idle_timer) {
            xTimerResetFromISR(s_idle_timer, &wake);
        }
        if (wake == pdTRUE) portYIELD_FROM_ISR();
    }
}

/* ════════════════════════════════════════════════════════════════
 *  Part 3：硬件和定时器初始化
 * ════════════════════════════════════════════════════════════════ */

static void gpio_init_all(void)
{
    gpio_config_t btn = {
        .intr_type    = GPIO_INTR_NEGEDGE,
        .mode         = GPIO_MODE_INPUT,
        .pin_bit_mask = (1ULL << BTN_BOOT_GPIO) | (1ULL << BTN_EXT_GPIO),
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&btn);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BTN_BOOT_GPIO, boot_isr, (void *)(uintptr_t)BTN_BOOT_GPIO);
    gpio_isr_handler_add(BTN_EXT_GPIO,  ext_isr,  (void *)(uintptr_t)BTN_EXT_GPIO);
    gpio_intr_enable(BTN_BOOT_GPIO);
    gpio_intr_enable(BTN_EXT_GPIO);

    printf("[HARD] GPIO 中断初始化完成\n");
}

/**
 * 创建三个软件定时器
 *
 * 【关键 API】
 * xTimerCreate("名字", 周期_ticks, pdTRUE/FALSE, 自定义ID, 回调函数)
 *                               ↑              ↑
 *                         pdTRUE=周期     (void*)任意值
 *                         pdFALSE=单次     传给回调
 */
static void timers_init(void)
{
    // ① 心跳定时器：周期模式，每 1000ms 触发一次
    //    pdTRUE = 自动重载（auto-reload），触发后自动重新计时
    s_heartbeat_timer = xTimerCreate(
        "hb", pdMS_TO_TICKS(1000), pdTRUE, (void *)0, heartbeat_timer_cb);

    // ② 空闲定时器：周期模式，每 10 秒触发一次
    //    每次按键时用 xTimerReset 重置它
    s_idle_timer = xTimerCreate(
        "idle", pdMS_TO_TICKS(AUTO_IDLE_MS), pdTRUE, (void *)0, idle_timer_cb);

    // ③ 消抖定时器：单次模式，只触发一次
    //    pdFALSE = 单次（one-shot），触发后停止
    s_debounce_timer = xTimerCreate(
        "db", pdMS_TO_TICKS(DEBOUNCE_MS), pdFALSE, (void *)0, debounce_timer_cb);

    assert(s_heartbeat_timer && s_idle_timer && s_debounce_timer);

    // 启动心跳和空闲定时器（消抖定时器在 ISR 中按需启动）
    xTimerStart(s_heartbeat_timer, 0);
    xTimerStart(s_idle_timer, 0);

    printf("[TIMER] 3 个软件定时器就绪\n");
    printf("  heartbeat: 周期 1000ms (auto-reload)\n");
    printf("  idle:     周期 10s   (auto-reload, 按键重置)\n");
    printf("  debounce: 单次 30ms  (one-shot, ISR 中启动)\n");
}

/* ════════════════════════════════════════════════════════════════
 *  Part 4：任务函数
 * ════════════════════════════════════════════════════════════════ */

/**
 * led_task — 用 vTaskDelayUntil 驱动的心跳灯
 *
 * 保留这个任务是为了和定时器心跳做对比。
 * 两个方案可以实现完全相同的行为，但：
 * - led_task:    需要独立任务栈（2048 字节）
 * - heartbeat_timer: 跑在共享的定时器服务任务中，无额外栈开销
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
 * 新增：配合消抖定时器（debounce_timer），ISR 触发后不在
 * key_task 里 vTaskDelay(30ms)，而是由定时器通知。
 *
 * 对比：
 *   旧方案: ISR → Queue → key_task vTaskDelay(30ms) → 确认
 *   新方案: ISR → Queue + StartTimer → key_task 等 TaskNotify → 确认
 */
static void key_task(void *arg)
{
    (void)arg;
    s_key_task_handle = xTaskGetCurrentTaskHandle();
    uint32_t gpio;
    printf("[KEY] 启动（消抖定时器模式），等待 BOOT...\n");

    while (1) {
        if (xQueueReceive(s_evt_queue, &gpio, portMAX_DELAY) == pdTRUE) {

            /* ── 方案 A（旧）：任务内消抖 ──
             * vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
             * if (gpio_get_level(BTN_BOOT_GPIO) != 0) continue;
             */

            /* ── 方案 B（新）：定时器消抖 ──
             * ISR 中已经启动了 debounce_timer（30ms 单次），
             * 这里等定时器回调发给我们的 TaskNotify 即可 */
            uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            if (notified == 0) {
                // 定时器没触发（可能是抖动，ISR 没启动定时器？）
                // 实际上 ISR 总是启动定时器的，这里做保守处理
                printf("[KEY] 消抖超时，丢弃\n");
                continue;
            }

            // 消抖时间到了，确认引脚
            if (gpio_get_level(BTN_BOOT_GPIO) != 0) {
                printf("[KEY] 消抖失败 — 虚假触发被过滤\n");
                continue;
            }

            /* 确认按压，计时 */
            TickType_t start = xTaskGetTickCount();
            while (gpio_get_level(BTN_BOOT_GPIO) == 0) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            uint32_t duration = (xTaskGetTickCount() - start) * portTICK_PERIOD_MS;

            led_cmd_t cmd = { .type = CMD_COLOR_SWITCH };

            if (duration >= 800) {
                cmd.data = 0;  // 颜色索引 0 = 关
                s_color_index = 0;
                printf("[BTN0 长按 %lums] → ⬛ 关闭\n", duration);
            } else {
                s_color_index = (s_color_index + 1) % COLOR_COUNT;
                cmd.data = s_color_index;
                printf("[BTN0 短按 %lums] → 颜色 #%u\n", duration, s_color_index);
            }
            xQueueSend(s_led_cmd_queue, &cmd, pdMS_TO_TICKS(100));
        }
    }
}

static void ext_key_task(void *arg)
{
    (void)arg;
    s_ext_key_task_handle = xTaskGetCurrentTaskHandle();
    printf("[EXT] 启动（TaskNotify 模式）...\n");

    while (1) {
        uint32_t cnt = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (cnt == 0) continue;

        vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        if (gpio_get_level(BTN_EXT_GPIO) != 0) continue;

        while (gpio_get_level(BTN_EXT_GPIO) == 0)
            vTaskDelay(pdMS_TO_TICKS(10));

        led_cmd_t cmd = { .type = CMD_POLICE_FLASH, .data = 0 };
        xQueueSend(s_led_cmd_queue, &cmd, pdMS_TO_TICKS(100));
        printf("[BTN1 按下] 通知=%lu → 🚨 警灯\n", cnt);
    }
}

/**
 * led_cmd_task — 统一处理所有 LED 指令
 *
 * 接收三种来源的指令：
 * 1. 按钮任务发来的颜色/警灯指令
 * 2. 心跳定时器发来的翻转指令
 * 3. 空闲定时器发来的自动换色指令
 *
 * 【概念】多路复用：不管指令是谁发的，接收端统一处理。
 *  这就是队列的优势——解耦发送方和接收方。
 */
static void led_cmd_task(void *arg)
{
    (void)arg;
    led_cmd_t cmd;
    ws2812_color_t color = COLOR_RED;
    ws2812_set_color(color);
    printf("[CMD] 启动 LED 指令处理器\n");

    while (1) {
        if (xQueueReceive(s_led_cmd_queue, &cmd, portMAX_DELAY) == pdTRUE) {

            switch (cmd.type) {

            case CMD_HEARTBEAT_TOGGLE:
                gpio_toggle(GPIO_NUM_2);
                break;

            case CMD_AUTO_NEXT:
                s_color_index = (s_color_index + 1) % COLOR_COUNT;
                color = s_color_table[s_color_index];
                ws2812_set_color(color);
                printf("[TIMER idle] 10秒无操作 → 自动换色 #%u\n", s_color_index);
                break;

            case CMD_COLOR_SWITCH:
                color = s_color_table[cmd.data];
                ws2812_set_color(color);
                printf("[WS2812] 颜色: R=%u G=%u B=%u\n",
                       color.red, color.green, color.blue);
                break;

            case CMD_POLICE_FLASH:
                printf("[WS2812] 🚨 警灯 3 秒\n");
                for (int i = 0; i < 15; i++) {
                    ws2812_color_t r = {.red = 128, .green = 0,   .blue = 0};
                    ws2812_color_t b = {.red = 0,   .green = 0,   .blue = 128};
                    ws2812_set_color(r); vTaskDelay(pdMS_TO_TICKS(100));
                    ws2812_set_color(b); vTaskDelay(pdMS_TO_TICKS(100));
                }
                ws2812_set_color(color);
                printf("[WS2812] 警灯结束\n");
                break;
            }
        }
    }
}

static void monitor_task(void *arg)
{
    (void)arg;
    printf("[MONITOR] 启动\n");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));

        portENTER_CRITICAL(&s_spinlock);
        uint32_t boot  = s_isr_boot_count;
        uint32_t ext   = s_isr_ext_count;
        uint32_t timer = s_timer_cb_count;
        portEXIT_CRITICAL(&s_spinlock);

        printf("\n══ 系统状态 [%lus] ══\n",
               (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS / 1000));
        printf("  ISR(BOOT):%lu  ISR(EXT):%lu  颜色:#%u\n",
               boot, ext, s_color_index);
        printf("  定时器回调:%lu 次\n", timer);
        printf("  空闲堆: %lu bytes\n", esp_get_free_heap_size());
        printf("══════════════════════\n\n");
    }
}

/* ════════════════════════════════════════════════════════════════
 *  Part 5：应用入口
 * ════════════════════════════════════════════════════════════════ */

void app_main(void)
{
    printf("\n╔══════════════════════════════════╗\n");
    printf("║  RTOS 进阶 02：软件定时器      ║\n");
    printf("║  Timer vs Task 对比训练        ║\n");
    printf("╚══════════════════════════════════╝\n\n");

    led_init();
    ESP_ERROR_CHECK(ws2812_init());
    gpio_init_all();

    s_evt_queue     = xQueueCreate(10, sizeof(uint32_t));
    s_led_cmd_queue = xQueueCreate(10, sizeof(led_cmd_t));
    assert(s_evt_queue && s_led_cmd_queue);

    timers_init();  // ★ 创建并启动三个定时器

    // 优先级分配
    // 10: LED 指令处理
    xTaskCreate(led_cmd_task, "led_cmd", 3072, NULL, 10, NULL);
    //  9: 外部按钮
    xTaskCreate(ext_key_task, "ext_key",2048, NULL, 9,  NULL);
    //  8: BOOT 按钮
    xTaskCreate(key_task,     "key",    2048, NULL, 8,  NULL);
    //  5: 心跳灯（vTaskDelay 方案，和定时器方案对比）
    xTaskCreate(led_task,     "led",    2048, NULL, 5,  NULL);
    //  1: 监控
    xTaskCreate(monitor_task, "monitor",4096, NULL, 1,  NULL);

    printf("\n══ 观察重点 ══\n");
    printf("  1. GPIO2 心跳灯有两种方式在闪：\n");
    printf("     - led_task (vTaskDelayUntil) ─ 独立任务\n");
    printf("     - heartbeat_timer (定时器)   ─ 定时器服务任务\n");
    printf("     两种都控制同一个 LED，会交替亮灭（看起来更快）\n");
    printf("  2. 10 秒不按键 → WS2812 自动切换颜色\n");
    printf("  3. 按任意键后 10 秒计时重置\n");
    printf("  4. key_task 消抖由 debounce_timer 驱动（单次定时器）\n");
    printf("     monitor 中 '定时器回调' 计数增长最快\n");
    printf("══════════════════\n\n");
}
