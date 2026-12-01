/* SPDX-License-Identifier: Apache-2.0
 * 中文：S31 运行时电源管理——有活动时锁最高主频，安静一段时间后降到空闲主频。
 *      这里不启用自动浅睡：锁屏浅睡由 sleep.c 的显式事务负责（关LCD、停SD、断轨、降引脚）。
 * English: S31 runtime power management: hold the max CPU frequency while the UI is active and
 *      drop to the idle frequency after a quiet period. Automatic light sleep stays off here;
 *      the lock-screen path in sleep.c owns that transaction explicitly (LCD off, SD parked,
 *      rails cut, pins held).
 *
 * 只做"降频"而不是"断电"：面板扫描、翻页、触摸反馈仍按需回到最高主频，
 * 因此交互延迟不受影响；省下来的是长时间静止阅读时那段空转电流。
 * Only the CPU frequency is scaled, never the rails: panel scans, page turns and touch
 * feedback return to max frequency on demand, so interaction latency is unchanged while the
 * idle current during long static reading goes down.
 */
#include "metalio_hw.h"

#include "esp_log.h"
#include "sdkconfig.h"

#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif

static const char *TAG = "metalio_power";

// 空闲主频。80MHz 在 S31 上是可选档位；若芯片/SDK 不接受，初始化会失败并保持原固定主频。
// Idle frequency. 80MHz is a valid S31 step; if the chip/SDK rejects the combination the
// initialisation logs and leaves the previous fixed frequency untouched.
#ifndef METALIO_PM_IDLE_MHZ
#define METALIO_PM_IDLE_MHZ 80
#endif

#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_active_lock;
static esp_pm_lock_handle_t s_render_lock;
static bool s_ready;
static bool s_active_held;
#endif

bool metalio_power_policy_ready(void) {
#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
    return s_ready;
#else
    return false;
#endif
}

void metalio_power_policy_init(void) {
#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
    if (s_ready) {
        return;
    }
    esp_pm_config_t config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = METALIO_PM_IDLE_MHZ,
        .light_sleep_enable = false,
    };
    esp_err_t err = esp_pm_configure(&config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure(%d..%d MHz): %s; keeping fixed %d MHz",
                 METALIO_PM_IDLE_MHZ, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                 esp_err_to_name(err), CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
        return;
    }
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "metalio_active", &s_active_lock) != ESP_OK) {
        // 锁没建成时必须把频率钉死：否则 PM 已生效却没有锁，面板会在空闲频率上扫描而欠载。
        // Without our locks PM would already scale and the panel would scan at the idle frequency,
        // so pin the frequency back to the fixed maximum instead.
        const esp_pm_config_t fixed = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .light_sleep_enable = false,
        };
        (void)esp_pm_configure(&fixed);
        ESP_LOGW(TAG, "PM lock allocation failed; pinned to fixed %d MHz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
        return;
    }
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "metalio_render", &s_render_lock) != ESP_OK) {
        const esp_pm_config_t fixed = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .light_sleep_enable = false,
        };
        (void)esp_pm_configure(&fixed);
        ESP_LOGW(TAG, "PM render lock allocation failed; pinned to fixed %d MHz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
        return;
    }
    s_ready = true;
    metalio_power_policy_active();
    ESP_LOGI(TAG, "runtime PM %d..%d MHz, automatic light sleep off",
             METALIO_PM_IDLE_MHZ, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
#else
    ESP_LOGI(TAG, "PM disabled in sdkconfig; CPU stays at the fixed frequency");
#endif
}

void metalio_power_policy_active(void) {
#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
    if (!s_ready || s_active_held) {
        return;
    }
    if (esp_pm_lock_acquire(s_active_lock) == ESP_OK) {
        s_active_held = true;
    }
#endif
}

void metalio_power_policy_idle(void) {
#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
    if (!s_ready || !s_active_held) {
        return;
    }
    esp_pm_lock_release(s_active_lock);
    s_active_held = false;
#endif
}

void metalio_power_policy_render_begin(void) {
#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
    if (s_ready) {
        (void)esp_pm_lock_acquire(s_render_lock);
    }
#endif
}

void metalio_power_policy_render_end(void) {
#if defined(CONFIG_PM_ENABLE) && CONFIG_PM_ENABLE
    if (s_ready) {
        esp_pm_lock_release(s_render_lock);
    }
#endif
}
