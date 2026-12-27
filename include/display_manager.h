#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <atomic>
#include <stdint.h>

#include "display_config.h"
#include "display_motion.h"
#include "display_snapshot.h"

namespace aircannect {

class DisplayDevice;
class MotionDevice;

class DisplayManager {
public:
    void configure(DisplayOrientation orientation, bool auto_rotate,
                   uint16_t timeout_s);
    bool begin();
    bool snapshot_due(uint32_t now_ms) const;
    void publish(const DisplaySnapshot &snapshot, uint32_t now_ms);
    void publish_therapy_telemetry(
        const TherapyTelemetrySnapshot &telemetry,
        int therapy_mode);

    bool available() const { return device_ != nullptr; }
    bool backlight_on() const { return backlight_visible_.load(); }
    void set_backlight(bool enabled);
    void toggle_backlight();
    void note_interaction();
    bool previous_page(bool interactive = true);
    bool next_page(bool interactive = true);

private:
    struct Field;
    struct RenderState;
    struct StatusRow;

    enum class BacklightRequest : uint8_t { None, Off, On };

    static void task_entry(void *context);
    void run();

    bool take_snapshot(DisplaySnapshot &snapshot, bool force);
    bool poll_motion(uint32_t now_ms);
    void apply_display_config();
    bool navigate_page(int8_t direction, bool interactive);
    bool motion_wake_blocked(uint32_t now_ms) const;
    void render(const DisplaySnapshot &snapshot, bool force);
    void render_idle(const DisplaySnapshot &snapshot, uint8_t page);
    uint8_t idle_page_count() const;
    void render_idle_dashboard(const DisplaySnapshot &snapshot, uint8_t part);
    void render_idle_latest(const DisplaySnapshot &snapshot, uint8_t part);
    void render_idle_period(const DisplaySnapshot &snapshot, uint8_t part);
    void render_therapy(const DisplaySnapshot &snapshot,
                        uint8_t page, uint8_t count);
    void render_therapy_primary(const DisplaySnapshot &snapshot);
    void render_therapy_metrics(const DisplaySnapshot &snapshot);
    void render_therapy_detail(const DisplaySnapshot &snapshot, uint8_t part);
    void draw_page_indicator(uint8_t page, uint8_t count);
    void draw_status_page(const char *title, uint16_t title_color,
                          uint8_t title_size, const StatusRow *rows,
                          uint8_t count, uint8_t part, bool pair_exports = false);

    Field &next_field();
    void flush_fields(bool full);
    void draw_text(int16_t x, int16_t y, int16_t width,
                   const char *text, uint16_t color, uint8_t size,
                   bool centered = false);
    void draw_panel(int16_t x, int16_t y,
                    int16_t width, int16_t height,
                    const char *label, const char *value,
                    uint16_t value_color, uint8_t value_size,
                    int16_t inset = 8, int16_t label_y = 5,
                    int16_t value_y = 18);
    void draw_centered(int16_t y,
                       const char *text,
                       uint16_t color,
                       uint8_t preferred_size);
    void draw_status_row(int16_t y,
                         int16_t height,
                         const char *label,
                         const char *value,
                         uint16_t value_color,
                         int16_t x = 0, int16_t width = 0);
    uint8_t text_size_for_width(const char *text,
                                uint8_t preferred_size,
                                int16_t max_width) const;

    DisplayDevice *device_ = nullptr;
    MotionDevice *motion_ = nullptr;
    TaskHandle_t task_ = nullptr;
    StaticSemaphore_t snapshot_lock_storage_ = {};
    SemaphoreHandle_t snapshot_lock_ = nullptr;
    DisplaySnapshot pending_snapshot_;
    uint32_t published_generation_ = 0;
    uint32_t rendered_generation_ = 0;

    // Display-task-only field descriptions, allocated in PSRAM.
    RenderState *render_state_ = nullptr;
    bool compact_layout_ = false;

    // Main-loop presentation cadence, independent of telemetry updates.
    uint32_t last_snapshot_ms_ = 0;
    bool snapshot_published_ = false;

    DisplayMotionPolicy motion_policy_;
    std::atomic<uint8_t> configured_rotation_{0};
    std::atomic<bool> auto_rotate_{true};
    std::atomic<bool> config_dirty_{false};

    // Requests cross tasks; idle timing and hardware state belong to run().
    std::atomic<uint32_t> idle_timeout_ms_{0};
    std::atomic<bool> interaction_pending_{false};
    std::atomic<BacklightRequest> backlight_request_{BacklightRequest::None};
    uint32_t last_interaction_ms_ = 0;
    uint32_t motion_wake_blocked_until_ms_ = 0;
    bool awake_ = true;
    std::atomic<bool> backlight_visible_{false};
    bool backlight_applied_ = false;

    std::atomic<bool> presentation_dirty_{false};
    std::atomic<bool> therapy_active_{false};
    std::atomic<uint8_t> idle_page_{0};
    std::atomic<uint8_t> therapy_page_{0};
    std::atomic<uint8_t> therapy_page_count_{1};
};

}  // namespace aircannect
