# S31 耗电与省电策略

中文：本文只针对 Metalio E-INK4 Plus 4.7（仓库内 `metalio47`，即 E4P / ESP32-S31）。
英文：This document covers only the Metalio E-INK4 Plus 4.7 (`metalio47`, the E4P, ESP32-S31).

Pico 板型（ESP32-S3）本次只共享无线退避那两条（`time_service.c` 与 BLE 组件由两板共用）；
降频与空闲轮询放宽只在 S31 生效，Pico 的主循环节拍和电源管理保持原样。
Pico (ESP32-S3) only shares the two radio back-offs (`time_service.c` and the BLE component are
board-neutral); frequency scaling and the wider idle poll are S31-only, so the Pico loop cadence
and power management stay exactly as they were.

## 1. 先看电流花在哪里

| 状态 | 主要开销 | 现状 |
| --- | --- | --- |
| 关机 / 定时关机 | 仅 RTC 与 TPS 静态电流 | 已有，本次不动 |
| 锁屏浅睡 | 面板轨已断、SD 停车、LCD deinit、CPU 浅睡 | 已实现且顺序被真机验证过，**本次不动** |
| 阅读中（屏幕静止） | CPU 主频与轮询、触摸芯片自身扫描、前光、TF 卡常挂、BLE/Wi-Fi 后台 | 本次优化前四项中的 CPU 与轮询 |
| 翻页 / 刷新 | TPS 上电 50 ms + 相扫描（12 ms/相，48 相约 576 ms） | 波形与供电顺序为冻结项，本次不动 |

结论：**真正能长期省下来的是「醒着但没在动」的那段时间**，而不是每次刷新的波形。刷新一页的电量
相对整机待机可以忽略；把空闲时的空转、射频重试和无效唤醒压下去才是关键。

## 2. 本次改动

### 2.1 运行时电源管理（DFS，默认开启）

- `boards/metalio47/sdkconfig.defaults` 新增 `CONFIG_PM_ENABLE=y`。
- `components/metalio_hw/metalio_power.c`：`metalio_power_policy_*` 在硬件初始化后配置
  `esp_pm_configure(max = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, min = METALIO_PM_IDLE_MHZ = 80, light_sleep = false)`。
- `boards/metalio47/src/main/app_main.c`：`read_pico_init()` 之后调用一次 `metalio_power_policy_init()`。
- `main/app/app_loop.c`：每轮醒来的第一件事回到最高主频；只有当页面静止且没有任何待处理动作超过
  `LOOP_QUIET_MS`（900 ms）时，才在等待期间降到空闲主频，并把轮询周期从 5 ms 放宽到
  `LOOP_TICK_IDLE_MS`（20 ms）。任何触摸、按键、待切页立刻回到 5 ms / 满频。
- 推屏与点击反馈额外用 `metalio_power_policy_render_begin/end` 固定最高主频：面板扫描的供数任务
  对行时序敏感，降频会欠载出多列。

**不启用 IDF 自动浅睡**（`light_sleep_enable = false`）。原因见 §4：面板每个相位都靠 ISR 逐行喂数、
TPS 靠毫秒级 `vTaskDelay` 走时序，自动浅睡的唤醒延迟会直接破坏这些窗口；浅睡继续由
`boards/metalio47/src/main/sleep.c` 的显式事务（关 LCD、SD 停车、断轨、引脚保持）负责。

如果芯片/SDK 不接受 80 MHz 这个档位，`esp_pm_configure` 会失败：代码只打一条警告并保持原来的
固定 300 MHz，行为与改动前一致。启动日志出现 `runtime PM 80..300 MHz, automatic light sleep off`
才说明生效。

### 2.2 BLE 翻页器断链重连退避

原来固定 4 s 重试，而单次连接尝试最长 10 s——翻页器关着或在范围外时，二者叠加实际上等于**持续扫描**，
这是待机耗电最大的一条路径。现在按失败次数退避：4 / 8 / 16 / 32 / 60 s（`BLE_PT_RECONNECT_MAX_MS`），
链路真正建立（`ENC_CHANGE` 成功）或用户主动要求重连时清零。翻页器回来仍能在最坏 60 s 内连上。

位置：`components/ble_page_turner/src/ble_page_turner.c`（`s_reconnect_fail`、`poll_locked()`、
`BLE_GAP_EVENT_ENC_CHANGE`、`reconnect_recent_requested()`、`ble_pt_reset_failure()`）。

### 2.3 离线对时失败退避

已保存 Wi-Fi 但路由不可达时，原来每 5 分钟重试一次、每次最长 30 s 扫描与关联，等于约 10% 占空在打
射频。现在每次真实失败把间隔翻倍（5 / 10 / 20 / 40 / 60 分钟封顶）；成功或用户主动请求对时清零。
离线每 6 小时一次的既有节奏不变。

位置：`main/time_service.c`（`CLOCK_RETRY_MAX_US`、`s_fail_count`）。配套更新
`tools/time_service_host_test.py` 的 `reset()`。

### 2.4 按键/扩展口 I2C 连读：已评估，暂不采用

`metalio_io_read()` 目前每 100 Hz 采样做两次单字节读（200 笔/s）。改成一次连读 IN0/IN1 本可减半，
但 `tools/metalio_deep_sleep_host_test.py` 按"I/O 调用序号"注入 9 个故障点并逐条验证回滚，改变调用
次数会让那组断言失效；收益只有约 3% 的 I2C 占用，不值得改既有驱动的故障注入基线。**需要时再连同
那条测试一起改。**

## 2.5 锁屏待机

锁屏后的等待分两条路，耗电差一个数量级：

| 条件 | 行为 | 电流量级 |
| --- | --- | --- |
| 默认（拿起唤醒关、定时关机开） | 主轴真进 `esp_light_sleep_start()`，每 ≤60 秒一个维护切片，10 分钟后同步 RTC 并硬件断电 | 浅睡级（约 1–3 mA），10 分钟后归零 |
| 打开了「拿起唤醒」 | **不进入浅睡**，30 ms 一轮醒着轮询加速度计 | 醒着级（数十 mA），整段锁屏持续 |

第二种是本固件里最大的一处待机耗电，原因在硬件：V1.5 的加速度计 INT1 没有接到主控
（`read_pico_init.c` 里 `READ_PICO_ACCEL_INT1 = GPIO_NUM_NC`），线索里没有中断可用，拿起唤醒只能靠
主控轮询。锁屏日志现在会明确告警：

```
S31 standby: pickup wake enabled; accelerometer INT is not wired, so the device stays awake
for the whole lock. Disable pickup wake for low standby current.
```

想省电就把设置里的「拿起唤醒」关掉；如果一定要保留拿起唤醒，需要另外一次改造（把轮询换成
短定时浅睡切片 + 每次醒来采样加速度计），那属于必须实机验收的改动，本次没有盲改。

新增的待机账每 60 秒打一行，用来判断锁屏到底有没有真的在睡：

```
S31 standby 60s: asleep=59800ms awake=200ms slices=1 last_defer=none
```

- `asleep` 来自 `esp_light_sleep_start()` 前后的 `esp_timer` 差值（浅睡后 `esp_timer` 会被补偿，
  所以差值就是真实睡下的时长）。
- `awake` 是同一段时间里醒着的部分：正常情况下应该只占总时长的百分之几。
- `last_defer` 是最近一次进不去浅睡的原因，例如 `usb`、`msc`、`ota`、`media=ESP_ERR_...`、
  `sleep=ESP_ERR_...`；`none` 表示一路通畅。

**如果这一行显示 `asleep` 很小而 `awake` 接近整段**，就是浅睡没进去，`last_defer` 会直接指名原因，
按原因处理即可（插着 USB、正在读卡、OTA、挂载失败等），不需要猜。

同时，锁屏等待开始前会把主频交回空闲档，唤醒/解锁时再要回满频：即使走到最坏情况（一直醒着），
也是 80 MHz 而不是 300 MHz 在空转。

## 3. 还能再压的三处（本次未改，属于产品决策）

1. **默认不自动锁屏**：设置里自动休眠默认是「关闭」，设备会一直醒着。这是最大的实际耗电来源，
   但也是用户可见的行为，改默认值需要你确认。
2. **前光常亮**：默认 30% 亮度、阅读时不降亮。可以在静止 N 分钟后降亮/关灯、触摸立即恢复（不写
   NVS 里的用户值），但这会明显被用户感知。
3. **触摸芯片常开扫描**：FT6336U 由驱动在后台 24/7 扫描（约 5 mA），只有锁屏/深睡才进 sleep。
   静止时下发低功耗扫描/IDLE 需要实机确认不会丢首点。

另外可选：阅读统计的 NVS 写入间隔（30 s）、TF 卡健康检查间隔（2 s）。都属于小幅收益，
风险在掉电丢一档统计或掉卡检测变慢，按需再动。

## 4. 为什么不开自动浅睡（技术依据）

- `lcd_driver.c`：帧启动是忙等与临界区，行数据由 VSYNC/EOF ISR 逐批喂入；唤醒延迟直接造成 FIFO 欠载。
- `metalio_hw.c`：TPS 上电 50 ms、PGOOD 5 ms 轮询靠 `vTaskDelay` 步进，`CONFIG_FREERTOS_HZ=1000`
  正是为了不把这些等待放大到 10 ms。
- LCD/RMT/PLL160 时钟源常开，只有 `epd_lcd_deinit()` 才释放；自动浅睡要真正省电就必须周期性重建
  这些外设，代价与现有锁屏路径同级，不适合秒级空闲。
- 前光是 LEDC 常开，自动浅睡前必须先关灯，否则是「边睡边亮」。

这些环节现有 `sleep.c` 都已经按原厂顺序处理过，所以方向是：**空闲只降频，浅睡仍走锁屏事务**。

## 5. 实机验证建议

1. 串口确认启动日志有 `runtime PM 80..300 MHz, automatic light sleep off`；若只有
   `keeping fixed 300 MHz`，说明该 SDK 不接受这个频率组合，行为等同改动前。
2. 用 USB 电流表或功耗计分别记录：开机后首页静止 2 分钟、阅读正文静止 5 分钟、连续翻页 10 页、
   锁屏浅睡 5 分钟、关机。对比改动前后同一场景。
3. 重点看三件事：翻页是否出现整列/整块残影或空白（供数欠载）、短按是否被吞（I2C 与去抖）、
   插着 USB 时是否仍能正常浅睡（`metalio_usb_blocks_sleep()` 会让 `last_input_ms` 持续刷新，
   插 USB 时保持满频是预期行为）。

## 6. 回退

- 只回退降频：删掉 `boards/metalio47/sdkconfig.defaults` 里的 `CONFIG_PM_ENABLE=y`，
  `metalio_power_policy_*` 会编译成空实现，行为回到固定 300 MHz。
- 只回退空闲放宽：把 `main/app/app_loop.c` 的 `LOOP_TICK_IDLE_MS` 改回 5 或 `LOOP_QUIET_MS` 调大。
- 只回退 BLE 退避：把 `BLE_PT_RECONNECT_MAX_MS` 改回 `BLE_PT_RECONNECT_MS`。
- 只回退对时退避：把 `CLOCK_RETRY_MAX_US` 改回 `CLOCK_RETRY_US`（两处退避都按同一常量计算）。

## 7. 英文摘要 / English summary

Runtime power management is enabled for the S31 board only: 300 MHz while the UI is active,
80 MHz plus a 20 ms poll period after 900 ms of quiet, and the max frequency forced for the
duration of every panel output because the line feeder underruns otherwise. Automatic light
sleep stays off: the panel ISR feeding, the millisecond TPS sequencing and the always-on
LCD/RMT/PLL160 clock sources cannot survive its wake latency, and `sleep.c` already owns a
verified explicit light-sleep transaction.

Two radio retries that used to run almost continuously are now backed off: BLE auto-reconnect
(4 s fixed with a 10 s attempt = continuous scanning) doubles to a 60 s cap and resets on a real
link, and offline clock calibration doubles from 5 minutes to a 60 minute cap, reset on success
or an explicit request. Reading both expander input ports in one I2C transaction would halve the
100 Hz key-sampling traffic, but the deep-sleep host regression injects nine faults by I/O call
ordinal, so the change was evaluated and dropped rather than reworking that fault baseline.

Not changed, because they are product decisions: auto-lock is off by default, the frontlight
never dims while idle, and the touch controller scans around the clock. Each needs an explicit
decision before it is touched.