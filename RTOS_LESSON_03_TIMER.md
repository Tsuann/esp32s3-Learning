# RTOS 进阶 03：软件定时器对比训练

> 上一课我们用 `vTaskDelay` / `vTaskDelayUntil` 做延时。这课学 FreeRTOS 的软件定时器——另一种"定时"方案。

---

## 1. 两种定时方案的本质区别

```
方案 A：任务 + vTaskDelayUntil         方案 B：软件定时器
─────────────────────────────          ─────────────────────

┌──────────────────────┐               ┌──────────────────────┐
│ led_task (独立任务)    │               │ heartbeat_timer      │
│ 栈: 2048 字节          │               │ (无独立栈)            │
│                        │               │                      │
│ while(1) {            │               │ 回调: toggle_gpio()  │
│   toggle();           │               └─────────┬────────────┘
│   vTaskDelayUntil();  │                         │
│ }                      │               ┌─────────┴────────────┐
└──────────────────────┘               │ 定时器服务任务          │
                                        │ (系统自带,所有定时器共用)│
                                        │ 栈: 系统分配            │
                                        └────────────────────────┘
```

| 维度 | 任务+vTaskDelay | 软件定时器 |
|------|-----------------|-----------|
| 内存 | 每个任务独立栈 (~2KB) | 共用定时器服务任务栈 |
| 回调限制 | 无限制，什么都能做 | ISR 级限制，不能阻塞 |
| 精确度 | 受任务调度影响 | 同样受调度影响（同级） |
| 复杂度 | 可以保存状态、循环 | 只能发信号给任务 |
| 适用场景 | 需要复杂处理、状态维护 | 简单周期触发、超时检测 |

---

## 2. 软件定时器的内部机制

### 定时器服务任务

FreeRTOS 在内核启动时会创建一个特殊的任务——**Timer Service Task**（定时器服务任务）。所有软件定时器的回调都在这个任务的上下文中执行。

```
定时器服务任务（系统自动创建）：
───────────────────────────────────

while(1) {
    检查定时器列表：有到期的吗？
      │
      ├─ 有 → 执行回调函数 → 周期定时器自动重载 → 标记唤醒
      │        ↓
      │   你的 heartbeat_timer_cb() 在这里执行！
      │        ↓
      │   90% 的时间 ← 定时器服务任务在阻塞等待下次到期时间
      │
      └─ 没有 → 等待下次到期时间
}
```

### 核心 API

```c
// 创建定时器
TimerHandle_t xTimerCreate(
    "name",           // 调试用名字
    period_ticks,     // 周期（tick 数）
    pdTRUE/pdFALSE,   // pdTRUE=自动重载(周期), pdFALSE=单次
    (void*)id,        // 传给回调的自定义 ID
    callback_func     // 回调函数指针
);
// 返回 TimerHandle_t，和队列句柄一样的概念

// 生命周期操作
xTimerStart(timer, wait_ticks);    // 启动定时器
xTimerStop(timer, wait_ticks);     // 停止定时器
xTimerReset(timer, wait_ticks);    // 重置定时器（重新开始计时）
xTimerDelete(timer, wait_ticks);   // 删除定时器

// ISR 中的版本
xTimerStartFromISR(timer, &wake);
xTimerStopFromISR(timer, &wake);
xTimerResetFromISR(timer, &wake);
```

### 三种定时器的图示

```
heartbeat_timer (周期, 1000ms):
─────────────────────────────────────────→
  ↓___1s___↓___1s___↓___1s___↓___1s___↓
█          █        █        █        █    回调触发
        (自动重载，无需手动干预)

idle_timer (周期, 10s, 按键重置):
─────────────────────────────────────────→
        ↓______10s______↓  ← 重置！
        █        ↓______10s______↓  ← 又重置！
按键:   ██████       ███████
      按一下重置     按一下又重置
      "10 秒没人碰按钮才触发"

debounce_timer (单次, 30ms):
─────────────────────────────────────────→
  ↓_30ms_↓
  █                                        只触发一次
       ↑                            (需要手动 xTimerStart 再用)
  ISR 触发时启动
```

---

## 3. 定时器回调的限制

**和 ISR 几乎一样的限制：**

```c
static void heartbeat_timer_cb(TimerHandle_t xTimer)
{
    // ✅ 可以做：
    s_timer_cb_count++;                         // 操作全局变量（注意保护）
    xQueueSend(s_queue, &data, 0);              // 非阻塞队列发送
    vTaskNotifyGiveFromISR(task_handle, &wake);  // 任务通知
    s_heartbeat_timer = xTimer;                 // 获取触发回调的定时器句柄

    // ❌ 不能做：
    // vTaskDelay(100);                          // 不能阻塞！
    // printf("hello\n");                        // 可能卡死！
    // xSemaphoreTake(mutex, portMAX_DELAY);     // 不能拿锁！
    // 任何耗时的操作
}
```

**为什么 printf 也不能？** printf 通过 UART 输出，UART FIFO 满了会阻塞等待——定时器服务任务被阻塞 = 所有定时器停止工作 = 系统级故障。

---

## 4. 定时器→任务通信的两种模式

### 模式 A：队列（本项目 heartbeat_timer）

```c
// 回调中：
led_cmd_t cmd = { .type = CMD_HEARTBEAT_TOGGLE };
xQueueSend(s_led_cmd_queue, &cmd, 0);

// 任务中：
xQueueReceive(s_led_cmd_queue, &cmd, portMAX_DELAY);
// 根据 cmd.type 做对应处理
```

### 模式 B：TaskNotify（本项目 debounce_timer）

```c
// 回调中：
vTaskNotifyGiveFromISR(s_key_task_handle, &wake);

// 任务中：
ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
```

### 选哪种？

| 场景 | 推荐 |
|------|------|
| 需要传数据 | Queue |
| 只需要"到了"这个信号 | TaskNotify |
| 多个接收方 | Queue |
| 需要缓存多次触发 | Queue（深度>1） |

---

## 5. 本项目三个定时器详解

### heartbeat_timer：替代 led_task

```
led_task（旧）:              heartbeat_timer（新）:
┌──────────────┐            ┌─────────────────────┐
│ 独立任务       │            │ 定时器服务任务中       │
│ 栈: 2048 字节  │            │ 无额外栈开销          │
│ while(1) {    │            │ 回调发 Queue 给       │
│   toggle();   │            │ led_cmd_task         │
│   vTaskDelay  │            │ 统一处理              │
│ }             │            └─────────────────────┘
└──────────────┘

省了一个任务！对于简单周期操作，定时器更划算。
```

### idle_timer：自动换色

```c
// ISR 中重置（每次按键）
xTimerResetFromISR(s_idle_timer, &wake);

// 如果 10 秒内没人按键 → 定时器到期 → 自动换色
// 相当于"屏保"逻辑
```

**设计模式**：用 `xTimerReset` 实现"X 秒无操作自动执行"——常见于超时检测、用户空闲检测。

### debounce_timer：单次消抖

```
传统消抖：ISR 统计 → key_task 等 30ms → 读引脚
定时器消抖：ISR 统计 → 启动 30ms 单次定时器 → 回调通知 key_task

key_task 不在 vTaskDelay 里占着栈，而是完全挂起等 TaskNotify
```

---

## 6. 动手实验

### 实验 1：观察定时器回调计数

启动后不按任何按钮，观察 monitor 输出：

```
══ 系统状态 [5s] ══
  定时器回调: 5 次     ← 心跳 1Hz × 5s = 5 次
══ 系统状态 [10s] ══
  定时器回调: 10 次
  ← 10 秒到了！WS2812 自动换色一次
```

### 实验 2：验证空闲自动换色

不碰按钮 10 秒，串口出现 `[TIMER idle] 10秒无操作 → 自动换色`。每 10 秒系统自动在颜色表里循环。

### 实验 3：对比两种 GPIO2 闪烁

GPIO2 同时在闪两次（略快的交替），因为有两套机制都在控制它：`led_task`（vTaskDelay）和 `heartbeat_timer`（定时器回调）。波形看起来是交替亮灭。

**实验**：注释掉 `app_main` 中 `xTaskCreate(led_task, ...)` 那行，重新编译。现在 GPIO2 的心跳完全由定时器驱动。观察和之前有什么区别。

### 实验 4：把空闲定时器改成单次

```c
s_idle_timer = xTimerCreate("idle", ..., pdFALSE, ...);
//                                    ↑
//                              从 pdTRUE 改成 pdFALSE
```

编译运行，按一次按钮后 10 秒不变色，再等 10 秒也不变。因为 `pdFALSE` 只触发一次。

**再改回来**，验证 `pdTRUE` 会持续触发。

### 实验 5：删除心跳定时器

在 `app_main` 末尾加一行 `xTimerDelete(s_heartbeat_timer, 0);`

观察 GPIO2 是否停止了一种闪烁（只剩 led_task 在闪）。

### 实验 6：定时器 vs 任务的栈开销

```c
// 注释掉 xTaskCreate(led_task, ...)，只用定时器
// 观察空闲堆大小变化 → 省了大约 2KB
```

---

## 总结

| 定时器类型 | API 标志 | 适用场景 |
|-----------|---------|---------|
| 周期定时器 | `pdTRUE` | 定期采集、心跳、轮询 |
| 单次定时器 | `pdFALSE` | 超时检测、消抖、延时触发 |
| 重置定时器 | `xTimerReset` | "最后一次事件后 N 秒执行" |

| 和大任务的区别 | 任务 | 定时器 |
|--------------|------|--------|
| 每个实例的栈 | 独立分配 | 共享 |
| 能做复杂操作 | ✅ | ❌ |
| 能保存局部状态 | ✅ | 只能全局变量 |
| 内存成本 | 高 | 低 |

---

## 7. 排查实录：为什么 10 秒定时器不触发？

运行后 WS2812 并没有在 10 秒后自动变色。排查过程：

**现象**：idle_timer 设了 10 秒周期，但等了好久都没触发。

**排查思路**：

| 怀疑点 | 验证方式 | 结论 |
|--------|---------|------|
| 定时器没创建？ | `assert` 通过了 | 不是 |
| 定时器没启动？ | `xTimerStart` 返回成功 | 不是 |
| 队列满了？ | 心跳 1Hz，深度 10，不应该 | 不是 |
| ISR 在偷偷重置定时器？ | **检查 ext_isr 的 xTimerResetFromISR 调用** | ⚠️ 可疑！ |

**真正原因**：GPIO4 浮空（没有接外部按钮），但配置了下降沿中断 + 上拉。浮空引脚受电磁干扰，随机产生低电平毛刺 → `ext_isr` 被假触发 → 每次假触发都在 ISR 里调用了 `xTimerResetFromISR(s_idle_timer, &wake)` → 空闲定时器每隔几秒就被重置，永远达不到 10 秒。

**修复**：把 GPIO4 中断配置改为 `GPIO_INTR_DISABLE`，接上真实按钮后再恢复。

```c
// 修复前（GPIO4 中断使能）：
.intr_type = GPIO_INTR_NEGEDGE,

// 修复后（暂时禁用）：
.intr_type = GPIO_INTR_DISABLE,
```

**教训**：不用的 GPIO 不要开中断。浮空引脚 + 中断 = 随机假触发 = 难以排查的 bug。

---

下一篇预告：**RTOS 进阶 04 — 信号量与互斥量**
