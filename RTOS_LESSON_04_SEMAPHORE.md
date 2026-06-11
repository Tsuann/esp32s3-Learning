# RTOS 进阶 04：信号量与互斥量

> 前面我们用 Queue 和 TaskNotify 做任务通信。这课学另外两种同步工具：信号量（Semaphore）和互斥量（Mutex）。

---

## 1. 三种对象的本质区别

```
互斥量 (Mutex):              二值信号量 (Binary Semaphore):    计数信号量 (Counting Semaphore):
┌──────────────────┐         ┌──────────────────┐            ┌──────────────────┐
│ 🔒 厕所门锁        │         │ 🚩 起跑旗          │            │ 🎫 停车位计数器      │
│                  │         │                  │            │                  │
│ 只有"锁的主人"      │         │ 谁都可以挥旗        │            │ 初始有 N 张票       │
│ 才能开锁           │         │ 谁都可以等旗        │            │ 领一张少一张         │
│                  │         │                  │            │ 还一张多一张         │
│ 自动优先级继承     │         │ 无优先级继承       │            │ 无优先级继承         │
└──────────────────┘         └──────────────────┘            └──────────────────┘
```

| 特性 | Mutex | Binary Sem | Counting Sem |
|------|-------|-----------|-------------|
| 所有权 | ✅ 只有持有者能释放 | ❌ 任何人可以 Give | ❌ 任何人可以 Give |
| 优先级继承 | ✅ 自动 | ❌ | ❌ |
| 初始状态 | 已释放（1） | **空（0）**，需先 Give | 自定义 |
| 典型用途 | 保护共享资源 | 任务间同步信号 | 资源池管理 |

---

## 2. Mutex — 互斥量

### 创建和使用

```c
// 创建（初始状态 = 已释放，可以直接 Take）
SemaphoreHandle_t mutex = xSemaphoreCreateMutex();

// 拿锁（阻塞等待）
if (xSemaphoreTake(mutex, portMAX_DELAY) == pdTRUE) {
    // ┌─ 临界区 ──────────────────────┐
    // │ 只有拿到锁的任务能进这里        │
    // │ 其他任务在这期间 Take → 阻塞    │
    ws2812_set_color(COLOR_RED);
    vTaskDelay(pdMS_TO_TICKS(500));
    // └────────────────────────────────┘
    xSemaphoreGive(mutex);  // 释放锁
}

// 非阻塞拿锁（本项目 auto_task 用）
if (xSemaphoreTake(mutex, 0) == pdTRUE) {
    // 拿到了
} else {
    // 锁被别人占着，不等待，直接跳过
}
```

### 本项目的 mutex 使用

```
WS2812 是共享资源，三个任务都想用它：

key_task (prio 10):   拿 mutex → 闪红灯 → 释放
flash_task (prio 9):  拿 mutex → 闪绿灯 → 释放
auto_task (prio 1):   拿 mutex(非阻塞) → 闪蓝灯 → 释放
                                   ↑
                          拿不到就跳过，不等待
```

```c
// key_task 和 flash_task：阻塞拿锁
xSemaphoreTake(s_ws2812_mutex, pdMS_TO_TICKS(3000));
// 等 3 秒，拿不到就放弃

// auto_task：非阻塞拿锁
xSemaphoreTake(s_ws2812_mutex, 0);
// timeout=0 → 拿不到立刻返回，不等待
```

### 优先级继承

这是 Mutex 独有的能力。没有它的话：

```
没有优先级继承（经典反转）：
─────────────────────────────────────────────────→
auto_task (prio 1):  拿到锁 ██[闪蓝灯]██...██
                                   ↑
key_task (prio 10):  Take(mutex) → 阻塞等锁
                                    ↑
                         永远等不到！因为 auto_task 是低优先级，
                         key_task 占着 CPU，auto_task 没机会释放锁
                         ↑ 这就是"优先级反转"

有优先级继承（ESP-IDF 的 Mutex）：
─────────────────────────────────────────────────→
auto_task (prio 1):  拿到锁 ██[闪蓝灯]██ → 释放
                                   ↑
key_task (prio 10):  Take(mutex) → 阻塞
                                   ↑
                         Mutex 检测到：锁被 prio 1 持有，prio 10 在等
                         → 临时把 auto_task 提升到 prio 10！
                         → auto_task 快速跑完 → 释放锁
                         → key_task 拿到锁
```

---

## 3. Binary Semaphore — 二值信号量

### 和 Mutex 的核心区别：无"所有权"概念

```c
// 二值信号量的"反常规"用法：
// 任务 A Give，任务 B Take — OK
// 任务 A Take，任务 B Give — 也 OK
// 和 Mutex 不同：不需要"谁拿锁谁释放"

// 创建（注意：初始为空！需要先 Give 才能 Take）
SemaphoreHandle_t sem = xSemaphoreCreateBinary();

// 任务 A：Give（"起跑信号"）
xSemaphoreGive(sem);     // 信号量 = 1

// 任务 B：Take（"等待起跑信号"）
xSemaphoreTake(sem, portMAX_DELAY);
// Take 成功后信号量自动 = 0，不需要手动重置
```

### 本项目的用法：key_task → flash_task 通知

```
key_task 按下按钮后：
  ...
  释放 mutex
  xSemaphoreGive(s_bin_sem);  ← "绿灯放行！"

flash_task 一直在等：
  xSemaphoreTake(s_bin_sem, portMAX_DELAY);  ← 阻塞等信号
  ↑ 被唤醒！
  拿 mutex → 闪绿灯 → 释放
```

### 二值信号量 vs TaskNotify

| | Binary Sem | TaskNotify |
|--|-----------|------------|
| 多个接收方 | ✅ 都可以 Take | ❌ 只能通知一个任务 |
| 速度 | 慢（有内部结构） | 快（任务 TCB 内置） |
| 适合 | 一对多广播 | 一对一快速通知 |

---

## 4. Counting Semaphore — 计数信号量

### 概念

```
电影院有 3 个座位（max=3, initial=3）：
─────────────────────────────────────
    
观众1 来了 → uxSemaphoreGetCount() = 2  ← Take 一次
观众2 来了 → uxSemaphoreGetCount() = 1
观众3 来了 → uxSemaphoreGetCount() = 0
观众4 来了 → xSemaphoreTake 阻塞！     ← 满座，排队等
观众1 走了 → xSemaphoreGive()          ← 释放一个座位
观众4 进场 ← 被唤醒
```

### 本项目用法：限流

```c
// 初始化：最多 3 个待处理请求
s_count_sem = xSemaphoreCreateCounting(3, 3);
//                                     ↑  ↑
//                                max=3  initial=3

// 每次按键：消耗一个额度
xSemaphoreTake(s_count_sem, pdMS_TO_TICKS(2000));
// 如果额度用完 → 等 2 秒 → 还拿不到 → 丢弃本次请求

// flash_task 执行完毕：归还一个额度
xSemaphoreGive(s_count_sem);
```

```
连续快速按 4 次按钮：

第1次: Take → count=2 ✅
第2次: Take → count=1 ✅
第3次: Take → count=0 ✅
第4次: Take → count=0 → 阻塞等 2 秒 → 超时 → 丢弃 ❌

串口输出：
[KEY] 第4次按下, count_sem -1
[KEY] count_sem 超时(2s), 丢弃本次请求
```

---

## 5. API 速查

```c
// 创建
xSemaphoreCreateMutex()             // Mutex
xSemaphoreCreateBinary()            // 二值信号量
xSemaphoreCreateCounting(max, init) // 计数信号量

// 获取（Take = P 操作 = "减一"）
xSemaphoreTake(sem, timeout)        // 阻塞/非阻塞获取
// timeout = portMAX_DELAY → 无限等
// timeout = 0            → 非阻塞
// timeout = pdMS_TO_TICKS(100) → 等 100ms

// 释放（Give = V 操作 = "加一"）
xSemaphoreGive(sem)                 // 任务中释放
xSemaphoreGiveFromISR(sem, &wake)   // ISR 中释放

// 查询
uxSemaphoreGetCount(sem)            // 查看计数信号量当前值
```

---

## 6. 动手实验

### 实验 1：观察 count_sem 限流

快速连按 BOOT 按钮 5 次，观察串口：

```
[KEY] 第1次按下, count_sem -1
[FLASH] bin_sem 收到! 拿 mutex...
[FLASH] 拿到 mutex → 闪绿灯 1 次
[FLASH] 释放 mutex
[KEY] 第2次按下, count_sem -1
...
[KEY] 第4次按下
[KEY] count_sem 超时(2s), 丢弃本次请求  ← 第 4 次被拒！
```

### 实验 2：观察 auto_task 的非阻塞拿锁

在 key_task 闪红灯期间（大约 2.4 秒），串口会显示 `[AUTO] mutex 忙，跳过本次`。红灯结束后 auto_task 再尝试就能拿到了。

### 实验 3：把 auto_task 改成阻塞拿锁

```c
// 把 timeout=0 改成 portMAX_DELAY：
xSemaphoreTake(s_ws2812_mutex, portMAX_DELAY);
```

auto_task 变成和 key_task 公平竞争——优先级低的等优先级高的释放。

### 实验 4：把 Mutex 改成二值信号量

```c
s_ws2812_mutex = xSemaphoreCreateBinary();
xSemaphoreGive(s_ws2812_mutex);  // 初始化为"可用"
```

按键多次，观察是否出现颜色混合（两个任务同时用 WS2812）。二值信号量没有所有权概念，谁都能 Give——可能导致"锁"被无关任务释放。

### 实验 5：增大 count_sem 额度

```c
s_count_sem = xSemaphoreCreateCounting(10, 10);
```

快速连按 10 次，所有请求都能入队，不再丢弃。

---

## 总结

| 选型指南 | 推荐 |
|---------|------|
| 保护共享资源（I2C/SPI/WS2812） | **Mutex** |
| 任务间发信号"可以开始了" | **Binary Semaphore** 或 **TaskNotify** |
| 一对一快速通知 | **TaskNotify** |
| 限制最大并发数 | **Counting Semaphore** |
| ISR 唤醒任务 | **Binary Semaphore** 或 **TaskNotify** |

| 行为 | Mutex | Binary Sem | Counting Sem |
|------|-------|-----------|-------------|
| Take 成功 | 计数 0，持有者=当前任务 | 计数 0 | 计数 -1 |
| Give 成功 | 计数 1，持有者=NULL | 计数 1 | 计数 +1 |
| 非持有者 Give | ❌ 断言失败 | ✅ 可以 | ✅ 可以 |
| 优先级继承 | ✅ | ❌ | ❌ |

下一篇预告：**RTOS 进阶 05 — microROS 入门**

---

## 7. 排查实录：两个经典坑

### 坑 1：二值信号量丢通知

**现象**：修改 `count_sem` 为 10 后，连按 5 次仍只有 1 次绿灯响应。

**排查**：count_sem=10 没问题。但 `s_bin_sem` 是二值信号量——最大值永远是 1。

```
key_task 连按 5 次：
  Give bin_sem → 1
  Give bin_sem → 还是 1（满的，无声丢失！）
  Give bin_sem → 还是 1（丢失！）

flash_task：
  Take bin_sem → 0（只醒来 1 次）
  Take bin_sem → 阻塞（空了！）
```

**修复**：把 bin_sem 改成计数信号量：

```c
// 修复前：
s_bin_sem = xSemaphoreCreateBinary();
// 修复后：
s_bin_sem = xSemaphoreCreateCounting(10, 0);  // max=10, 初始=0
```

**教训**：二值信号量只能做"有/无"标志。事件排队必须用计数信号量。

### 坑 2：排队事件的消抖误判

**现象**：改完信号量后连按 10 次，只有前 2~3 次被处理。

**排查**：key_task 从队列取出事件后，会读物理引脚验证：

```c
vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
if (gpio_get_level(BTN_BOOT_GPIO) != 0) continue;  // ← 罪魁祸首
```

队列里的事件可能来自几秒前——此时物理按钮早已松开（HIGH）。消抖检查把所有排队事件都当作"假触发"丢弃了。第一个事件能通过仅仅是因为它被立即处理时按钮还按着。

**修复**：ISR 的硬件 NEGEDGE 触发已经过滤了噪声，任务中不需要重复检查：

```c
s_btn_presses++;  // 立即计数，不检查物理引脚
```

**教训**：ISR 延迟处理模式中，不要用"读物理引脚"来验证排队事件。事件入队时是有效的，出队时硬件状态早已改变。

