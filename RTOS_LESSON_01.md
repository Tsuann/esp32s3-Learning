# RTOS 进阶 01：中断管理与任务通信

> 硬件：ESP32-S3 | GPIO2=心跳灯 | GPIO48=WS2812 | GPIO0=BOOT按钮 | GPIO4=外部按钮

---

## 目录

1. [程序架构](#1-程序架构)
2. [ISR 黄金法则](#2-isr-黄金法则)
3. [ISR→Queue→Task 延迟处理](#3-isrqueuetask-延迟处理)
4. [ISR→TaskNotify 零拷贝通知](#4-isrtasknotify-零拷贝通知)
5. [软件消抖与长短按识别](#5-软件消抖与长短按识别)
6. [任务优先级与抢占](#6-任务优先级与抢占)
7. [共享变量的保护](#7-共享变量的保护)
8. [vTaskDelay vs vTaskDelayUntil](#8-vtaskdelay-vs-vtaskdelayuntil)
9. [队列的非阻塞轮询](#9-队列的非阻塞轮询)
10. [动手实验清单](#10-动手实验清单)

---

## 1. 程序架构

```
┌──────────┐  ISR(下降沿)  ┌──────────┐  xQueueSendFromISR  ┌──────────────┐
│  GPIO0   │ ────────────→ │ boot_isr │ ─────────────────→ │   key_task   │
│ (BOOT按钮)│               │  统计+入队 │    s_evt_queue      │ 消抖+长短按   │
└──────────┘               └──────────┘                     └──────┬───────┘
                                                                   │ ws2812_color_t
┌──────────┐  ISR(下降沿)  ┌──────────┐  vTaskNotifyGiveFromISR   │ s_color_queue
│  GPIO4   │ ────────────→ │ ext_isr  │ ───────────────┐          ↓
│ (外部按钮)│               │  统计+通知 │                 │       ┌──────────────┐
└──────────┘               └──────────┘                 │       │ ws2812_task  │
                                                         │       │ RMT 驱动      │
                                                         │       │ 颜色+警灯     │
                                                         │       └──────────────┘
                                                         │              ↑
┌──────────┐                                            │    s_police_queue
│  GPIO2   │ ← led_task (vTaskDelayUntil 1Hz)           │
│ (心跳LED) │                                            │       ┌──────────────┐
└──────────┘                                            └──────→│ ext_key_task │
                                                                  │ TaskNotify   │
┌────────────┐                                                     │ 警灯触发      │
│  monitor   │ 5s 周期打印系统状态                                  └──────────────┘
└────────────┘
```

### 数据流向总结

| 通道 | 发送方 | 接收方 | 方式 | 适用场景 |
|------|--------|--------|------|---------|
| s_evt_queue | boot_isr (ISR) | key_task | Queue | ISR→Task，一对多可扩展 |
| s_color_queue | key_task | ws2812_task | Queue | Task→Task，传结构体 |
| s_police_queue | ext_key_task | ws2812_task | Queue | Task→Task，覆盖写 |
| TaskNotify | ext_isr (ISR) | ext_key_task | TaskNotify | ISR→Task，一对一最快 |

---

## 2. ISR 黄金法则

### 五大铁律

```
 ISR 中                |  ISR 中禁止
───────────────────────┼─────────────────────────
 ✅ 标记事件            |  ❌ vTaskDelay / 任何阻塞
 ✅ xQueueSendFromISR  |  ❌ xQueueSend (非ISR版本)
 ✅ vTaskNotifyGiveFromISR |  ❌ printf / ESP_LOGx
 ✅ portENTER_CRITICAL_ISR |  ❌ 拿 mutex
 ✅ portYIELD_FROM_ISR |  ❌ 复杂计算 / 长时间循环
```

### 代码对比

**正确做法（本项目的 boot_isr）：**
```c
static void IRAM_ATTR boot_isr(void *arg)
{
    // ✅ 只做统计（一行）
    portENTER_CRITICAL_ISR(&s_isr_spinlock);
    s_isr_boot_count++;
    portEXIT_CRITICAL_ISR(&s_isr_spinlock);

    // ✅ 把事件抛给任务处理
    uint32_t gpio = (uint32_t)(uintptr_t)arg;
    BaseType_t wake = pdFALSE;
    xQueueSendFromISR(s_evt_queue, &gpio, &wake);
    if (wake == pdTRUE) portYIELD_FROM_ISR();
}
```

**错误做法（千万不要）：**
```c
// ❌ ISR 里做消抖（延时 50ms！中断被阻塞 50ms）
static void bad_isr(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(50));  // 直接 crash
    printf("Button pressed\n");     // 可能卡死
}
```

### 为什么 ISR 要短？

```
有消抖在 ISR 中:                   消抖在任务中:
┌──────────────────────┐          ┌──────────────────────┐
│ ISR: ████████████████│  50ms   │ ISR: ██              │  5μs
│ 其他ISR: ⏳⏳⏳⏳⏳⏳⏳⏳│ 全阻塞  │ 其他ISR: ████████████│ 正常响应
│ 任务:   ⏳⏳⏳⏳⏳⏳⏳⏳│ 全阻塞  │ 任务:   ...消抖处理... │ 任务中做
└──────────────────────┘          └──────────────────────┘
```

### IRAM_ATTR 是什么？

```c
static void IRAM_ATTR boot_isr(void *arg)  // 函数放在 IRAM（指令RAM）
```

ESP32 的 Flash 在写操作期间不可读。如果 ISR 函数在 Flash 中，恰好在 Flash 写入时触发中断 → **crash**。`IRAM_ATTR` 把函数放在内部 SRAM 的指令区，保证中断随时可响应。

---

## 3. ISR→Queue→Task 延迟处理

这是本项目的 **BOOT 按钮路径**：

```
boot_isr (ISR)               key_task (任务)
──────────────               ──────────────
xQueueSendFromISR()    ──→   xQueueReceive()
  (只标记事件, 5μs)            │
                              ├ 消抖 30ms
                              ├ 计时按压时长
                              ├ 区分长短按
                              └ 发指令给 ws2812_task
```

### 关键代码

**ISR 侧：** `xQueueSendFromISR` 的第 4 个参数 `wake` 为什么重要？

```c
BaseType_t wake = pdFALSE;
xQueueSendFromISR(s_evt_queue, &gpio, &wake);

// 如果不写这行，key_task 要到下一个 SysTick（1ms 后）才能运行
if (wake == pdTRUE) portYIELD_FROM_ISR();
```

`portYIELD_FROM_ISR()` 的意思是："ISR 结束后不要回到被中断的任务，直接切换到 key_task"。这叫做 **抢占式上下文切换**。

```
没有 portYIELD_FROM_ISR:
ISR → 被中断的低优先级任务 → ...(1ms后SysTick)→ key_task
                                    ↑ 浪费了 1ms

有 portYIELD_FROM_ISR:
ISR → key_task（立即）
       ↑ 零延迟
```

### 任务侧：xQueueReceive 超时

```c
xQueueReceive(s_evt_queue, &gpio, portMAX_DELAY)
//                                 ^^^^^^^^^^^^^^
//                                 无限等待。任务会一直阻塞
//                                 直到队列有数据，不消耗 CPU
```

---

## 4. ISR→TaskNotify 零拷贝通知

这是本项目的 **外部按钮路径**。对比两种方式的差异：

### 对比表

| 维度 | Queue | TaskNotify |
|------|-------|------------|
| 内存 | 需要 xQueueCreate 分配 | 任务 TCB 自带的 32bit 值 |
| 拷贝 | 拷贝数据到队列 | 无拷贝 |
| 锁 | 有内部锁 | 原子操作 |
| 速度 | 基准 | **快 ~45%** |
| 适合 | 一对多 / 传数据 | 一对一 / 纯信号 |
| 数据量 | 任意大小 | 仅 32bit |
| 容量 | 队列深度（可缓存多条） | 1 个计数器 |

### ISR 侧代码

```c
static void IRAM_ATTR ext_isr(void *arg)
{
    if (s_ext_key_task_handle) {
        BaseType_t wake = pdFALSE;
        vTaskNotifyGiveFromISR(s_ext_key_task_handle, &wake);
        //                                         ^^^^^^
        //               直接把 ext_key_task 的通知计数 +1
        if (wake == pdTRUE) portYIELD_FROM_ISR();
    }
}
```

### 任务侧代码

```c
uint32_t notify_cnt = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
//                                     ^^^^^^  ^^^^^^^^^^^^^^
//                                  取出后清零  无限等待
```

`notify_cnt` 的值是"收到通知的次数"。如果在任务处理期间 ISR 又触发，这个值会 > 1。**这就是硬件消抖的线索**——一次真实按压可能产生多次中断。

### 一个生动的比喻

```
Queue:
  快递员(ISR) → 快递柜(队列) → 你(任务)
  可以放包裹(数据)，可以存多个

TaskNotify:
  快递员(ISR) → 在你家门口按下门铃→计数+1 → 你(任务)
  只能让你知道"有人来了"，不带东西
  但比快递柜快一倍
```

---

## 5. 软件消抖与长短按识别

### 为什么需要消抖？

机械按钮在按下/释放时会产生几十微秒的电平振荡：

```
理想:  ──────┐           ┌──────
              └───────────┘
现实:  ──────┐┌┐┌┐┌┐┌┐┌┐┌┐┌──────
              └┘└┘└┘└┘└┘└┘└┘
              ↑ 抖动 10-20ms
```

一个下降沿中断可能会触发 5~10 次！必须消抖。

### 本项目的消抖方案

```c
// 30ms 状态机消抖（key_task 中）
vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));  // 等 30ms
if (gpio_get_level(BTN_BOOT_GPIO) != 0) {
    continue;  // 已经弹起来了 → 噪声，丢弃
}
// 确认是真实按压，继续处理...
```

**原理**：真正的按压持续几百毫秒，抖动只有 10-20ms。等 30ms 后如果还在低电平，说明不是噪声。

### 为什么用 30ms？

```
     抖动期 (~15ms)   稳定期
     ├──────┤    ├──────────────┤
──────┘┌┐┌┐┌┐┌┐└──────────────────────
      └┘└┘└┘└┘
                    ↑ 30ms 后采样 → 确认

按压力度:  轻按 0.3~0.5s,  重按 1~3s
消抖窗口:  30ms 够过滤所有机械抖动
```

### 长短按识别

```c
// 计时按压时长
TickType_t press_start = xTaskGetTickCount();
while (gpio_get_level(BTN_BOOT_GPIO) == 0) {
    vTaskDelay(pdMS_TO_TICKS(10));  // 每 10ms 轮询
}
uint32_t duration = (xTaskGetTickCount() - press_start) * portTICK_PERIOD_MS;

if (duration >= 800) {
    // 长按 → 关灯
} else {
    // 短按 → 切换颜色
}
```

```
短按(<800ms) → 颜色循环
长按(>=800ms) → 强制关闭
```

---

## 6. 任务优先级与抢占

### 本项目优先级分配

```
优先级 10 (最高): ws2812_task   — 动画流畅，不能被耽误
优先级  9:        ext_key_task  — TaskNotify 路径
优先级  8:        key_task      — ISR→Queue 路径
优先级  5:        led_task      — 心跳灯，少闪一下无感
优先级  1 (最低): monitor_task  — 后台统计，无所谓
优先级  0:        IDLE task     — 系统自动
```

### 抢占演示

```
场景：monitor_task 正在打印时，按下 BOOT 按钮

时间轴:
───────────────────────────────────────────────→

monitor_task (prio 1):  ═══[打印中...]═══    ═══继续打印═══
                                         ↘ 抢占    ↗ 恢复
key_task (prio 8):                        [消抖+处理]
ws2812_task (prio 10):                    [更新颜色]
```

monitor_task 的打印不会丢，但会被暂停。这就是 **抢占式调度**。

### 实验：观察抢占

把 `led_task` 优先级临时改成 10（最高），观察心跳灯是否变得更精准。

---

## 7. 共享变量的保护

### 问题

```c
// s_isr_boot_count 被两个 ISR 同时访问！
// 核0: boot_isr 正在 s_isr_boot_count++
// 核1: ext_isr  也在 s_isr_boot_count++  // ← 不对，这里是 s_isr_ext_count++
//                               但读写同一个 spinlock！
```

ESP32-S3 是双核，两核可能同时触发 ISR，操作同一个变量时必须保护。

### 解决方案：Spinlock

```c
static portMUX_TYPE s_isr_spinlock = portMUX_INITIALIZER_UNLOCKED;

// ISR 中：
portENTER_CRITICAL_ISR(&s_isr_spinlock);
s_isr_boot_count++;                    // 临界区：一次只有一个核心能进
portEXIT_CRITICAL_ISR(&s_isr_spinlock);

// 任务中（monitor_task）：
portENTER_CRITICAL(&s_isr_spinlock);   // ← 注意：没有 _ISR 后缀
uint32_t boot_cnt = s_isr_boot_count;  // 任务中用 portENTER_CRITICAL
uint32_t ext_cnt  = s_isr_ext_count;
portEXIT_CRITICAL(&s_isr_spinlock);
```

### 三个宏的区别

| 宏 | 使用场景 | 行为 |
|----|---------|------|
| `portENTER_CRITICAL(lock)` | 任务中 | 拿 spinlock + 禁任务切换 |
| `portENTER_CRITICAL_ISR(lock)` | ISR 中 | 只拿 spinlock（ISR 已经没有任务切换了） |
| `portENTER_CRITICAL_SAFE(lock)` | 通用 | 自动检测 ISR 还是任务，自动选择 |

### volatile 的作用

```c
static volatile uint32_t s_isr_boot_count = 0;
//     ^^^^^^^^
// 告诉编译器：这个变量的值可能在任何时刻被改变（ISR 或另一个核心）
// 不要优化它！每次都从内存重新读取
```

没有 `volatile` 时，编译器可能把变量缓存到寄存器，导致任务读到的永远是旧值。

---

## 8. vTaskDelay vs vTaskDelayUntil

### vTaskDelay

```c
// 每次延迟都是"从调用这一刻开始算"
while (1) {
    gpio_toggle(GPIO_NUM_2);
    vTaskDelay(pdMS_TO_TICKS(1000));  // 从 toggle 完成开始算 1s
}
// 实际周期 = 1000ms + toggle 执行时间 ≈ 1001ms（误差累积！）
```

### vTaskDelayUntil

```c
// 基于"绝对时刻"调度，自动修正误差
TickType_t last_wake = xTaskGetTickCount();
while (1) {
    gpio_toggle(GPIO_NUM_2);
    vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(1000));
    // 不管 toggle 花了多久，下次唤醒时间 = last_wake + 1000ms
}
// 实际周期总是 1000ms（无漂移）
```

### 图解

```
vTaskDelay:                     vTaskDelayUntil:
│←──1000ms──→│←──1000ms──→│    │←1000ms→│←1000ms→│←1000ms→│
█            █▌            █    █        █        █
    ↑              ↑                   ↑  漂移自动修正
   1ms 偏移累积                         总是准时
```

---

## 9. 队列的非阻塞轮询

ws2812_task 需要同时响应两个队列（颜色切换 + 警灯），但不能阻塞在某一个上。

```c
// ❌ 阻塞版本：等颜色队列时，警灯指令被忽略
xQueueReceive(s_color_queue, &new_color, portMAX_DELAY);  // 阻塞！

// ✅ 非阻塞版本：轮询两个队列
if (xQueueReceive(s_color_queue, &new_color, 0) == pdTRUE) {
    // 处理颜色切换
}
if (xQueueReceive(s_police_queue, &police_trigger, 0) == pdTRUE) {
    // 处理警灯
}
vTaskDelay(pdMS_TO_TICKS(50));  // 50ms 后再轮询一次
```

**timeout=0** 的意思是"看一眼队列，有数据就取，没数据立刻返回"。这就是非阻塞轮询。

### xQueueSend vs xQueueOverwrite

```c
xQueueSend(s_queue, &data, timeout);     // 正常入队，队满则等待/超时
xQueueOverwrite(s_queue, &data);         // 覆盖队尾，队满也不阻塞
```

本项目用 `xQueueOverwrite` 发送颜色指令，因为**只关心最新颜色**，旧的覆盖掉无所谓。队列深度设为 1 就够了。

---

## 10. 动手实验清单

按顺序完成，每个实验约 15 分钟。

### 实验 1：观察 ISR 触发计数

**操作**：快速连续按 BOOT 按钮 10 次，观察 monitor_task 输出的 ISR 计数。

**问题**：为什么 ISR 计数可能比实际按压次数多？

<details>
<summary>答案</summary>
机械抖动导致一次按压触发多次中断。消抖逻辑在任务中过滤掉了虚假触发，但 ISR 计数器记录了每一次。
</details>

---

### 实验 2：验证 TaskNotify 的速度优势

**修改**：把 `ext_isr` 改成用 Queue 发送（和 BOOT 一样），对比两种方式的 ISR 计数增长速率。

**预期**：改后不会看到明显的计数差异（都是微秒级），但 Queue 的内存占用量会多几十字节。

---

### 实验 3：任务优先级反转实验

**修改**：把 `monitor_task` 的优先级临时改成 11（最高）。

**观察**：按按钮后，ws2812 的颜色切换有无延迟？串口输出有什么变化？

**理解**：monitor_task 在 `vTaskDelay` 时让出 CPU，所以高优先级也不会饿死其他任务。但如果 monitor_task 里有死循环会怎样？

E (30280) task_wdt: Task watchdog got triggered. The following tasks/users did not reset the watchdog in time:
E (30280) task_wdt:  - IDLE0 (CPU 0)
E (30280) task_wdt: Tasks currently running:
E (30280) task_wdt: CPU 0: monitor
E (30280) task_wdt: CPU 1: IDLE1
E (30280) task_wdt: Print CPU 0 (current core) backtrace
死循环短时间内容，因为双核存在，其他的任务还能运行。但是由于长时间占用cpu0，无法喂狗，watchdog会触发

---

### 实验 4：消抖时间实验

**修改**：把 `DEBOUNCE_MS` 从 30 改成 5 和 100，各编译一次。

**观察**：
- 5ms：串口会出现"消抖失败"的假触发吗？
- 100ms：按钮响应有延迟感吗？

**结论**：消抖是工程权衡，30ms 是经验最优值。

---

### 实验 5：vTaskDelay vs vTaskDelayUntil

**修改**：把 `led_task` 中的 `vTaskDelayUntil` 替换为 `vTaskDelay`，运行 10 分钟。

**观察**：用秒表计时，心跳灯的闪烁周期逐渐漂移了吗？（需要长时间观察）

---

### 实验 6：栈溢出检测

**修改**：把 `ws2812_task` 创建时的栈大小从 3072 改成 512：

```c
xTaskCreate(ws2812_task, "ws2812", 512, NULL, 10, NULL);
```

**观察**：运行后 crash 了吗？monitor_task 最后输出的栈使用接近 0 吗？

**理解**：ESP-IDF 会默认启用栈溢出检测，栈溢出时触发 panic。

---

### 实验 7：加一个"双击"检测

**挑战**：在 `key_task` 中增加双击检测（两次短按间隔 < 500ms），双击触发 WS2812 显示紫色。

**提示**：
1. 记录上一次短按的时间戳
2. 如果两次短按间隔 < 500ms，发送紫色指令

---

## 总结

| 你学到的 | 具体知识点 |
|---------|-----------|
| ISR 设计 | IRAM_ATTR、FromISR API、portYIELD_FROM_ISR |
| 中断→任务 | xQueueSendFromISR、vTaskNotifyGiveFromISR |
| 消抖 | 30ms 状态机消抖、825ms 长短按识别 |
| 抢占 | 任务优先级、抢占式调度 |
| 共享变量 | volatile、portMUX_TYPE、spinlock |
| 定时 | vTaskDelay vs vTaskDelayUntil |
| 队列 | 阻塞接收、非阻塞轮询、xQueueOverwrite |
| 栈管理 | uxTaskGetStackHighWaterMark、栈溢出检测 |

下一篇预告：**RTOS 进阶 02 — 双核编程与 SMP 调度**
