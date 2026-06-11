# RTOS 进阶 02：队列深度剖析

> 读完这篇，你会知道队列里面到底发生了什么

---

## 1. 队列是什么

不严谨但好懂的说法：**队列就是 FreeRTOS 管的一根水管。**

```
一头往里塞数据 (xQueueSend)
       ↓
┌──────────────────────────────┐
│ [item3] [item2] [item1] ← 出口│  ← 另一头往外取数据 (xQueueReceive)
└──────────────────────────────┘
              ↑
          先入先出 (FIFO)
```

严谨的说法：

> 队列是 FreeRTOS 内核管理的一个**线程安全**、**支持阻塞等待**的 FIFO 数据结构。它不仅仅是数组——它集成了任务调度器。

---

## 2. xQueueCreate 做了什么

```c
s_color_queue = xQueueCreate(1, sizeof(ws2812_color_t));
//                           ↑              ↑
//                     队列深度（能存几条）  每条多大（字节）
```

当你调用这行时，FreeRTOS 干了两件事：

```
1. 分配一块内存
   data = malloc(1 × sizeof(ws2812_color_t) + 队列头部结构体)
   = malloc(3 + ~60)  ≈ 64 字节

2. 在这块内存里搭好结构：

   ┌─────────── 队列头部（~60字节）──────────┐
   │  uxLength         = 1     ← 能存几条      │
   │  uxItemSize       = 3     ← 每条 3 字节    │
   │  uxMessagesWaiting = 0   ← 当前有几条      │
   │  pcHead → ────────────┐                    │
   │  pcTail → ──────────┐ │                    │
   │  xTasksWaitingToSend │ │  ← 等着"发送"的任务列表
   │  xTasksWaitingToReceive│  ← 等着"接收"的任务列表
   ├──────────────────────┼─┼────────────────────┤
   │  pcWriteTo → [item0] │ │  ← 数据区          │
   │              (3字节)  │ │                    │
   │  pcReadFrom ─────────┘ │                    │
   └────────────────────────┴────────────────────┘
```

### pcHead / pcTail / pcWriteTo / pcReadFrom 是什么

```
队列深度=4，item 大小=1 字节，环形缓冲区：

   [0]  [1]  [2]  [3]
   ┌────┬────┬────┬────┐
   │ A  │ B  │    │    │
   └────┴────┴────┴────┘
     ↑    ↑         ↑
   pcHead  │       pcTail
   pcRead  │
         pcWrite

   pcHead  = 永远指向第 0 个槽（不移动）
   pcTail  = 永远指向最后槽+1（不移动）
   pcWrite = 下一条数据写到哪里（移动）
   pcRead  = 下一条数据从哪里读（移动）

   当 pcWrite == pcRead 时：
   - 如果不绕回 → 队列为空
   - 如果绕回了 → 队列为满
```

---

## 3. xQueueSend 的内部流程

以 `xQueueSend(s_color_queue, &color, 0)` 为例：

```
调用 xQueueSend(q, &data, 0)
         │
         ▼
   ┌─ ① 关中断（进入临界区）
   │     保证以下操作不被 ISR 打断
   │
   ├─ ② 队列满了吗？
   │     uxMessagesWaiting == uxLength ?
   │      │
   │      ├── 满了 ──→ timeout > 0? ──→ 把自己加入 xTasksWaitingToSend
   │      │                               阻塞等位置空出来
   │      │            timeout == 0? ──→ 返回 errQUEUE_FULL
   │      │
   │      └── 没满 ──→ 继续
   │
   ├─ ③ 把数据拷贝到 pcWriteTo 指向的位置
   │     memcpy(pcWriteTo, &color, sizeof(color));
   │
   ├─ ④ pcWriteTo 后移一格（环形，到头就绕回 pcHead）
   │     uxMessagesWaiting++
   │
   ├─ ⑤ 检查：有没有任务正在等数据？
   │     看 xTasksWaitingToReceive 列表
   │      │
   │      └── 有等待者 ──→ 把等待者移到就绪列表
   │                      如果有更高优先级 → 标记需要切换
   │
   └─ ⑥ 开中断（退出临界区）
        如果需要切换 → 触发 PendSV（下个时钟节拍做上下文切换）
```

### 图解一次 send + receive

```
初始：队列空
┌──┬──┬──┬──┐
│  │  │  │  │  uxMessagesWaiting = 0
└──┴──┴──┴──┘
  ↑W ↑R

① send(COLOR_RED):
  拷贝到 W 位置
┌─────┬──┬──┬──┐
│ RED │  │  │  │  uxMessagesWaiting = 1
└─────┴──┴──┴──┘
       ↑W ↑R
  如果此时有任务在等接收 → 唤醒它

② receive():
  从 R 位置拷贝出去
┌─────┬──┬──┬──┐
│ RED │  │  │  │  uxMessagesWaiting = 0
└─────┴──┴──┴──┘
       ↑W ↑R
  W 和 R 重合 → 队列为空
```

---

## 4. xQueueReceive 的阻塞魔法

这是队列最厉害的地方：

```c
xQueueReceive(s_evt_queue, &gpio, portMAX_DELAY);
//                                  ^^^^^^^^^^^^^^
//                                  一直等，等到有数据为止
```

**阻塞期间发生了什么？**

```
① 调用 xQueueReceive
② 队列为空 → 把当前任务加入 xTasksWaitingToReceive 列表
③ 把当前任务状态从 Running → Blocked
④ 调用调度器：选下一个就绪任务来跑
⑤ ── CPU 跑了别人的任务，你的任务"睡着了" ──
⑥ ── 过了不知道多久... ISR 触发，boot_isr 调用 xQueueSendFromISR ──
⑦ FreeRTOS 发现 xTasksWaitingToReceive 里有这个任务
⑧ 把任务状态从 Blocked → Ready
⑨ 如果这个任务优先级高 → 立刻切换过来执行
⑩ xQueueReceive 返回 pdTRUE，得到数据
```

**CPU 开销：阻塞期间 CPU 一点都没浪费**——没有轮询、没有死循环。这就是 RTOS 和裸机编程最大的区别。

---

## 5. 普通 Send vs FromISR vs Overwrite

```c
// 1. 任务中发送，队满则等
xQueueSend(q, &data, pdMS_TO_TICKS(100));
//                    ^^^^^^^^^^^^^^^^^
//                    等 100ms，还满就返回 errQUEUE_FULL

// 2. ISR 中发送（本项目 BOOT 按钮用）
xQueueSendFromISR(q, &data, &wake);
//                          ^^^^^^
//                    队满直接失败（ISR 不能等）
//                    写成功后，如果有高优先级任务在等接收
//                    → wake = pdTRUE → 触发上下文切换

// 3. 覆盖发送（本项目颜色指令用）
xQueueOverwrite(q, &data);
// 队满也写，覆盖最旧的那条
// 适合"只关心最新值"的场景，队列深度通常设为 1

// 4. 任务中发送，不等
xQueueSend(q, &data, 0);
// timeout = 0 → 队满立刻返回 errQUEUE_FULL
```

### 本项目中的对应关系

```c
// boot_isr (ISR 侧)              → 用 xQueueSendFromISR
// key_task (任务侧，收)           → 用 xQueueReceive(..., portMAX_DELAY)

// key_task (任务侧，发颜色)       → 用 xQueueOverwrite（只关心最新颜色）
// ws2812_task (任务侧，收颜色)    → 用 xQueueReceive(..., 0) 非阻塞轮询

// ext_key_task (任务侧，发警灯)   → 用 xQueueOverwrite
// ws2812_task (任务侧，收警灯)    → 用 xQueueReceive(..., 0) 非阻塞轮询
```

---

## 6. 队列深度怎么选

```
深度=10:  ┌─┬─┬─┬─┬─┬─┬─┬─┬─┬─┐  能缓存 10 条
          └─┴─┴─┴─┴─┴─┴─┴─┴─┴─┘  适合：ISR 触发比处理快（突发缓冲）

深度=1:   ┌─┐                      只能缓存 1 条
          └─┘                      适合：只关心最新值（覆盖旧值）
```

本项目：
- `s_evt_queue` 深度 10：按键可能快速连击，先存着。即使 key_task 来不及处理也不会丢。
- `s_color_queue` 深度 1：只关心最新颜色，`xQueueOverwrite` 覆盖旧的。
- `s_police_queue` 深度 1：同上。

---

## 7. 和裸机编程的对比

```
裸机（超级循环）:
while (1) {
    if (button_pressed) {    ← 主动轮询，一直耗 CPU
        handle_button();
    }
    if (serial_available) {
        handle_serial();
    }
    // 所有检查都在跑，CPU 100%
}

RTOS（队列阻塞）:
key_task:  xQueueReceive(q, &evt, portMAX_DELAY);
           // 没数据时 → 阻塞，CPU 用 0%        ← 不轮询
           // 有数据时 → 自动唤醒                ← 零延迟
```

---

## 8. 总结

| 问题 | 答案 |
|------|------|
| 队列是谁的机制？ | FreeRTOS 内核原生功能，不是 ESP-IDF 加的 |
| 为什么比全局变量好？ | 线程安全、支持阻塞、ISR 能用 |
| 队列存什么？ | 按字节拷贝，你传结构体也行 |
| 队列大小有限吗？ | 创建时你指定深度，满了就等/失败/覆盖 |
| 阻塞时 CPU 在干嘛？ | 跑别的任务，不浪费 |
| ISR 为什么用 FromISR 版本？ | ISR 不能阻塞等待，FromISR 版本队满立即返回 |

### 和上一课串联

```
01 课学的：                   02 课学的：
┌─────────────────┐          ┌─────────────────┐
│ ISR 不能阻塞      │          │ 队列是怎么实现     │
│ ISR 必须短        │   ──→   │ "不阻塞地传递数据"  │
│ 用任务处理耗时操作  │          │ 的                │
└─────────────────┘          └─────────────────┘

两者结合：ISR 用 xQueueSendFromISR 把数据塞进队列，耗时处理在
被唤醒的任务里做。队列是 ISR 和任务之间的"安全通道"。
```

下一篇预告：**RTOS 进阶 03 — 信号量与互斥量的区别**
