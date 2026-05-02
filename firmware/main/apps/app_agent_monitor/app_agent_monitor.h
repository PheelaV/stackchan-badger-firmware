/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <lvgl.h>
#include <mooncake.h>
#include <hal/hal.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

class WebSocket;

class AppAgentMonitor : public mooncake::AppAbility {
public:
    AppAgentMonitor();
    ~AppAgentMonitor();

    void onCreate() override;
    void onOpen() override;
    void onRunning() override;
    void onClose() override;

    struct AgentEvent {
        std::string id;
        std::string source;
        std::string agent_id;
        std::string agent_name;
        std::string agent_color;
        std::string event;
        std::string title;
        std::string message;
        std::string severity;
    };

private:
    enum class MotionMode {
        NoHeadTracking = 0,
        Normal,
        Quiet,
    };

    struct TrackingCommand {
        std::string command;
        float x          = 0.0f;
        float y          = 0.0f;
        float confidence = 0.0f;
        int speed        = 180;
    };

    std::unique_ptr<WebSocket> _websocket;
    std::thread _frame_upload_thread;
    std::atomic_bool _frame_upload_active {false};
    std::mutex _mutex;
    std::queue<std::string> _message_queue;
    std::queue<HeadPetGesture> _gesture_queue;
    std::vector<AgentEvent> _notification_stack;
    uint32_t _last_reconnect_attempt   = 0;
    uint32_t _last_status_tick         = 0;
    uint32_t _alert_until_tick         = 0;
    uint32_t _top_press_tick           = 0;
    uint32_t _last_top_release_tick    = 0;
    uint32_t _last_confirm_top_release_tick = 0;
    uint32_t _last_confirm_screen_release_tick = 0;
    uint32_t _clear_confirm_until_tick = 0;
    uint32_t _screen_press_tick        = 0;
    uint32_t _tracking_suppressed_until = 0;
    uint32_t _next_frame_upload_tick   = 0;
    uitk::Vector2i _home_angles;
    uitk::Vector2i _movement_home_angles;
    lv_point_t _screen_press_point {};
    size_t _active_notification_index = 0;
    int _head_touch_connection        = -1;
    bool _is_connected                = false;
    bool _alert_visible               = false;
    bool _top_is_pressed              = false;
    bool _has_home_angles             = false;
    bool _has_movement_home_angles    = false;
    bool _clear_confirm_visible       = false;
    bool _clear_hold_fired            = false;
    bool _pet_hold_fired              = false;
    bool _screen_is_pressed           = false;
    bool _screen_hold_fired           = false;
    bool _screen_moved                = false;
    bool _camera_stream_enabled       = false;
    HeadPetGesture _pending_swipe     = HeadPetGesture::None;
    MotionMode _motion_mode           = MotionMode::Normal;

    lv_obj_t* _alert_panel   = nullptr;
    lv_obj_t* _alert_type_bar = nullptr;
    lv_obj_t* _alert_agent_bar = nullptr;
    lv_obj_t* _alert_agent   = nullptr;
    lv_obj_t* _alert_event   = nullptr;
    lv_obj_t* _alert_message = nullptr;
    lv_obj_t* _alert_meta    = nullptr;
    lv_obj_t* _clear_confirm_panel = nullptr;
    lv_obj_t* _clear_confirm_title = nullptr;
    lv_obj_t* _clear_confirm_hint  = nullptr;

    void connect_bridge();
    void process_messages();
    void process_bridge_message(const std::string& msg);
    void process_head_gestures();
    void process_head_gesture(HeadPetGesture gesture);
    void process_hold_timers();
    void process_screen_touch();
    void process_camera_stream();
    void send_camera_frame();
    void join_camera_upload_thread();
    void handle_event(const AgentEvent& event);
    void present_event(const AgentEvent& event, bool from_stack);
    void show_next_notification();
    void show_clear_confirmation(std::string_view source);
    void cancel_clear_confirmation();
    void confirm_clear_notifications();
    void hide_clear_confirmation_locked();
    void clear_notification_stack();
    void cycle_motion_mode();
    void reset_tracking_to_home();
    void show_pet_reaction();
    void handle_tracking_command(const TrackingCommand& command);
    void send_bridge_status(std::string_view event_name);
    bool movement_allowed() const;
    bool tracking_allowed() const;
    bool camera_stream_allowed() const;
    bool has_clearable_notifications() const;
    uitk::Vector2i movement_home() const;
    std::string mode_label() const;
    void set_status_speech(std::string_view message);
    void create_alert_view();
    void destroy_alert_view();
    void show_alert(const AgentEvent& event, uint32_t type_color, uint32_t agent_color);
    void update_alert_view();
};
