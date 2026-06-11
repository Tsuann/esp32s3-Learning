/**
 * ═════════════════════════════════════════════════════════════════
 *  RTOS 进阶 03：信号量与互斥量专项训练
 *
 *  硬件：ESP32-S3, GPIO2=LED, GPIO0=BOOT, GPIO48=WS2812
 *
 *  核心概念：
 *    1. 互斥量(Mutex) — 保护共享资源，一次只有一个任务能拿锁
 *    2. 优先级继承 — Mutex 自动防止优先级反转
 *    3. 二值信号量(Binary Semaphore) — 任务间同步信号
 *    4. 计数信号量(Counting Semaphore) — 资源池管理
 *    5. 阻塞 vs 非阻塞拿锁 — timeout 的实战
 *
 *  程序架构：
 *
 *  ┌──────────┐  ISR     ┌──────────┐  Queue    ┌──────────────┐
 *  │  GPIO0   │ ───────→ │ boot_isr │ ───────→  │  key_task    │
 *  │  (BOOT)  │          └──────────┘           │              │
 *  └──────────┘                                │ 拿 ws2812_mutex│
 *                                               │ 闪红灯 3 次    │──┐
 *                                               │ 释放 mutex     │  │
 *                                               │ Give bin_sem   │  │
 *                                               └──────┬─────────┘  │
 *                                                      │            │
 *  ┌──────────────┐                                   │            │
 *  │ flash_task   │←─ xSemaphoreTake(bin_sem) ────────┘            │
 *  │ (等二值信号量)│                                                 │
 *  │ 拿 mutex      │←──────────────────────────────────────────────┘
 *  │ 闪绿灯 1 次   │        ws2812_mutex
 *  │ 释放 mutex    │      (保护 WS2812)
 *  └──────────────┘
 *
 *  ┌──────────────┐
 *  │ auto_task    │  每 5 秒尝试拿 mutex（非阻塞）
 *  │ (低优先级)    │  拿到 → 闪蓝 → 释放
 *  │              │  拿不到 → 打印 "忙，跳过"
 *  └──────────────┘
 *
 *  ┌──────────────┐
 *  │ monitor_task │  每 5 秒打印各信号量/mutex 状态
 *  └──────────────┘
 *
 *  key_task 按下后：
 *    1. 拿 ws2812_mutex（阻塞等，直到 auto_task 或 flash_task 释放）
 *    2. 闪红灯 3 次（独占 WS2812）
 *    3. 释放 mutex
 *    4. Give bin_sem → 唤醒 flash_task
 *    5. flash_task 拿 mutex → 闪绿灯 1 次 → 释放
 *
 *  如果 auto_task 正占着 mutex → key_task 优先级更高
 *  → Mutex 自动把 auto_task 的优先级临时提升（优先级继承）
 *  → auto_task 不会被 key_task 永远阻塞
 * ═════════════════════════════════════════════════════════════════
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"        // ← 信号量和互斥量 API
#include "driver/gpio.h"
#include "LED.h"
#include "WS2812.h"

/* ════ 硬件 ════════════════════════════════════════════════════ */
#define BTN_BOOT_GPIO   GPIO_NUM_0
#define DEBOUNCE_MS     30

/* ════ 颜色 ════════════════════════════════════════════════════ */
static const ws2812_color_t COLOR_OFF   = {.red = 0,   .green = 0,   .blue = 0};
static const ws2812_color_t COLOR_RED   = {.red = 128, .green = 0,   .blue = 0};
static const ws2812_color_t COLOR_GREEN = {.red = 0,   .green = 128, .blue = 0};
static const ws2812_color_t COLOR_BLUE  = {.red = 0,   .green = 0,   .blue = 128};

/* ════ 全局变量 ════════════════════════════════════════════════ */
static QueueHandle_t   s_evt_queue;

// ★ 三个核心对象：
static SemaphoreHandle_t s_ws2812_mutex;   // 互斥量：保护 WS2812
static SemaphoreHandle_t s_bin_sem;        // 二值信号量：按键事件通知
static SemaphoreHandle_t s_count_sem;      // 计数信号量：限制并发闪烁请求

static volatile uint32_t s_isr_count   = 0;
static volatile uint32_t s_btn_presses = 0;
static portMUX_TYPE s_spinlock = portMUX_INITIALIZER_UNLOCKED;

/* ════════════════════════════════════════════════════════════════
 *  Part 1：ISR
 * ════════════════════════════════════════════════════════════════ */

static void IRAM_ATTR boot_isr(void *arg)
{
    s_isr_count++;
    uint32_t gpio = (uint32_t)(uintptr_t)arg;
    BaseType_t wake = pdFALSE;
    xQueueSendFromISR(s_evt_queue, &gpio, &wake);
    if (wake == pdTRUE) portYIELD_FROM_ISR();
}

/* ════════════════════════════════════════════════════════════════
 *  Part 2：初始化
 * ════════════════════════════════════════════════════════════════ */

static void hw_init(void)
{
    gpio_config_t btn = {
        .intr_type    = GPIO_INTR_NEGEDGE,
        .mode         = GPIO_MODE_INPUT,
        .pin_bit_mask = (1ULL << BTN_BOOT_GPIO),
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&btn);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BTN_BOOT_GPIO, boot_isr, (void *)(uintptr_t)BTN_BOOT_GPIO);
    gpio_intr_enable(BTN_BOOT_GPIO);
}

/**
 * 创建信号量和互斥量
 *
 * 【关键 API 对比】
 *
 * xSemaphoreCreateMutex()
 *   → 创建互斥量，初始状态为"已释放"
 *   → 只有"锁"的持有者才能释放它
 *   → 自动支持优先级继承
 *
 * xSemaphoreCreateBinary()
 *   → 创建二值信号量，初始状态为"空"（不可用）
 *   → 任何任务都可以 Give/Take
 *   → 没有优先级继承
 *
 * xSemaphoreCreateCounting(max, initial)
 *   → 创建计数信号量，初始计数 = initial
 *   → 用于管理有限资源
 */
static void sync_objects_init(void)
{
    // ① 互斥量：保护 WS2812
    s_ws2812_mutex = xSemaphoreCreateMutex();
    // xSemaphoreGive(s_ws2812_mutex);
    assert(s_ws2812_mutex);

    // ② 计数信号量（通知队列）：每次按键累加一个通知，不会丢失
    //    改用计数信号量替代二值信号量 —— 快速连按也能全记录
    s_bin_sem = xSemaphoreCreateCounting(10, 0);  // max=10, 初始=0 (空)

    // ③ 计数信号量：最多允许 3 个待处理的闪烁请求
    //    初始计数 = 3（三个请求额度都可用）
    s_count_sem = xSemaphoreCreateCounting(10, 10);
    assert(s_count_sem);

    printf("[SYNC] 信号量/互斥量初始化完成\n");
    printf("  ws2812_mutex: 互斥量 (已释放)\n");
    printf("  bin_sem:      二值信号量 (空, 等待 Give)\n");
    printf("  count_sem:    计数信号量 (max=3, cur=3)\n");
}

/* ════════════════════════════════════════════════════════════════
 *  Part 3：共用函数 — 安全地操作 WS2812
 * ════════════════════════════════════════════════════════════════ */

/**
 * 闪烁 WS2812 N 次（需要先拿到 mutex）
 *
 * 这个函数演示了"拿锁→使用→释放"的标准范式。
 * 调用者必须在外部先拿到 s_ws2812_mutex。
 */
static void ws2812_flash(ws2812_color_t color, int times, int delay_ms)
{
    for (int i = 0; i < times; i++) {
        ws2812_set_color(color);
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
        ws2812_set_color(COLOR_OFF);
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

/* ════════════════════════════════════════════════════════════════
 *  Part 4：任务
 * ════════════════════════════════════════════════════════════════ */

/**
 * key_task — BOOT 按钮处理
 *
 * 每次按下：
 *  1. 先消耗一个 count_sem 额度（如果额度用完就阻塞等待）
 *  2. 拿 ws2812_mutex（阻塞等待，直到拿到锁）
 *  3. 闪红灯 3 次
 *  4. 释放 mutex
 *  5. Give bin_sem → 通知 flash_task
 */
static void key_task(void *arg)
{
    (void)arg;
    uint32_t gpio;
    printf("[KEY] 启动\n");

    while (1) {
        if (xQueueReceive(s_evt_queue, &gpio, portMAX_DELAY) == pdTRUE) {

            s_btn_presses++;

            // 消抖：ISR 已用硬件 NEGEDGE 过滤，任务中不再重复检查物理引脚
            // （队列事件可能来自几秒前的按钮动作，引脚早已释放）

            // ★ 消耗一个计数信号量额度
            //   如果连续快速按按钮 >3 次，第4次会阻塞在这里等别人释放额度
            if (xSemaphoreTake(s_count_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
                printf("[KEY] count_sem 超时(2s), 丢弃本次请求\n");
                continue;
            }

            printf("[KEY] 第%lu次按下, count_sem -1\n", s_btn_presses);

            // ★ 拿互斥量（阻塞等待，直到 WS2812 空闲）
            if (xSemaphoreTake(s_ws2812_mutex, pdMS_TO_TICKS(3000)) == pdTRUE) {

                printf("[KEY] 拿到 mutex → 闪红灯 3 次\n");
                ws2812_flash(COLOR_RED, 3, 200);
                printf("[KEY] 释放 mutex\n");

                xSemaphoreGive(s_ws2812_mutex);  // ★ 释放互斥量
            } else {
                printf("[KEY] mutex 超时(3s), 放弃\n");
            }

            // ★ Give 二值信号量：通知 flash_task
            xSemaphoreGive(s_bin_sem);
        }
    }
}

/**
 * flash_task — 等待二值信号量，被唤醒后闪烁绿灯
 *
 * 二值信号量的工作方式：
 * - 初始为空 → xSemaphoreTake 阻塞
 * - key_task Give → 信号量变为"有" → flash_task 被唤醒
 * - flash_task Take 成功后 → 信号量自动变回"空"
 */
static void flash_task(void *arg)
{
    (void)arg;
    printf("[FLASH] 启动，等待 bin_sem...\n");

    while (1) {
        // ★ 等二值信号量（阻塞，直到 key_task Give）
        if (xSemaphoreTake(s_bin_sem, portMAX_DELAY) == pdTRUE) {

            printf("[FLASH] bin_sem 收到! 拿 mutex...\n");

            // ★ 拿互斥量
            if (xSemaphoreTake(s_ws2812_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {

                printf("[FLASH] 拿到 mutex → 闪绿灯 1 次\n");
                ws2812_flash(COLOR_GREEN, 1, 300);
                printf("[FLASH] 释放 mutex\n");

                xSemaphoreGive(s_ws2812_mutex);

                // 释放一个计数信号量额度
                xSemaphoreGive(s_count_sem);
            }
        }
    }
}

/**
 * auto_task — 自动闪烁，用非阻塞方式拿锁
 *
 *  和 key_task 的区别：
 *  - key_task: 阻塞拿锁（拿不到就等）
 *  - auto_task: 非阻塞拿锁（拿不到就跳过）
 *
 *  演示 xSemaphoreTake(mutex, 0) 的用法。
 *  同时演示优先级继承的效果。
 */
static void auto_task(void *arg)
{
    (void)arg;
    printf("[AUTO] 启动 (低优先级, 非阻塞拿锁)\n");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));  // 每 5 秒尝试一次

        printf("[AUTO] 尝试拿 mutex (非阻塞)...\n");

        // ★ 非阻塞拿锁：timeout = 0
        if (xSemaphoreTake(s_ws2812_mutex, 0) == pdTRUE) {

            printf("[AUTO] 拿到 mutex → 闪蓝灯 2 次\n");
            ws2812_flash(COLOR_BLUE, 2, 150);
            printf("[AUTO] 释放 mutex\n");

            xSemaphoreGive(s_ws2812_mutex);

        } else {
            printf("[AUTO] mutex 忙，跳过本次\n");
        }
    }
}

/**
 * led_task — GPIO2 心跳灯（vTaskDelayUntil 标准写法）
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
 * monitor_task — 打印信号量和 mutex 状态
 */
static void monitor_task(void *arg)
{
    (void)arg;
    printf("[MONITOR] 启动\n");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(5000));

        uint32_t sec = xTaskGetTickCount() * portTICK_PERIOD_MS / 1000;

        // ★ uxSemaphoreGetCount：查看信号量当前计数
        UBaseType_t count_sem_val = uxSemaphoreGetCount(s_count_sem);

        printf("\n══ 系统状态 [%lus] ══\n", sec);
        printf("  按钮按下: %lu 次, ISR触发: %lu 次\n", s_btn_presses, s_isr_count);
        printf("  count_sem 剩余额度: %u / 3\n", (unsigned int)count_sem_val);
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
    printf("║  RTOS 进阶 03：信号量与互斥量  ║\n");
    printf("╚══════════════════════════════════╝\n\n");

    led_init();
    ESP_ERROR_CHECK(ws2812_init());
    hw_init();

    s_evt_queue = xQueueCreate(10, sizeof(uint32_t));
    assert(s_evt_queue);

    sync_objects_init();  // ★ 创建 mutex + bin_sem + count_sem

    // 任务优先级：
    //  10: key_task     (最高 — 用户交互)
    //   9: flash_task   (响应 bin_sem)
    //   5: led_task     (心跳)
    //   3: monitor_task (监控)
    //   1: auto_task    (最低 — 经常被抢)
    xTaskCreate(key_task,     "key",  2048, NULL, 10, NULL);
    xTaskCreate(flash_task,   "flash",2048, NULL, 9,  NULL);
    xTaskCreate(led_task,     "led",  2048, NULL, 5,  NULL);
    xTaskCreate(monitor_task, "mon",  4096, NULL, 4,  NULL);
    xTaskCreate(auto_task,    "auto", 2048, NULL, 1,  NULL);

    printf("\n══ 操作指南 ══\n");
    printf("  BOOT 短按 → 红灯 3 次 → 绿灯 1 次（通过 bin_sem）\n");
    printf("  连续快速按 4 次 → 第 4 次被 count_sem 限流\n");
    printf("  auto_task 每 5 秒非阻塞尝试（忙就跳过）\n");
    printf("══════════════\n\n");
}
