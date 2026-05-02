/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "app_agent_monitor.h"

#include <ArduinoJson.hpp>
#include <assets/assets.h>
#include <board.h>
#include <hal/board/hal_bridge.h>
#include <hal/board/stackchan_camera.h>
#include <hal/hal.h>
#include <mooncake_log.h>
#include <smooth_lvgl.hpp>
#include <stackchan/avatar/decorators/decorators.h>
#include <stackchan/stackchan.h>
#include <web_socket.h>
#include <jpg/image_to_jpeg.h>
#include <esp_heap_caps.h>

#include <apps/common/common.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace mooncake;
using namespace stackchan;

static const std::string_view _tag = "AgentMonitor";
static constexpr uint32_t PET_HOLD_MS = 700;
static constexpr uint32_t CLEAR_HOLD_MS = 1600;
static constexpr uint32_t DOUBLE_TAP_MS = 500;
static constexpr uint32_t SWIPE_MAX_HOLD_MS = 650;
static constexpr uint32_t CONFIRM_TIMEOUT_MS = 6000;
static constexpr uint32_t SCREEN_TAP_MAX_MS = 450;
static constexpr uint32_t CAMERA_FRAME_INTERVAL_MS = 1000;
static constexpr uint8_t CAMERA_FRAME_JPEG_QUALITY = 28;
static constexpr size_t CAMERA_FRAME_MAX_WS_BYTES = 65535;
static constexpr int SCREEN_DRAG_CANCEL_PX = 36;
static constexpr float TRACKING_MIN_CONFIDENCE = 0.52f;
static constexpr const char* GOOSEBERRY_AGENT_MONITOR_BUILD =
    "gooseberry-agent-monitor ws-camera-v2 " __DATE__ " " __TIME__;

#ifndef CONFIG_GOOSEBERRY_BRIDGE_URL
#define CONFIG_GOOSEBERRY_BRIDGE_URL "ws://127.0.0.1:8765/gooseberry"
#endif

#ifndef CONFIG_GOOSEBERRY_BRIDGE_TOKEN
#define CONFIG_GOOSEBERRY_BRIDGE_TOKEN ""
#endif

static std::string lower_copy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

static std::string upper_copy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    return value;
}

static std::string clipped(std::string value, size_t max_len)
{
    if (value.size() > max_len) {
        value = value.substr(0, max_len - 3) + "...";
    }
    return value;
}

static std::string agent_display_name(const AppAgentMonitor::AgentEvent& event)
{
    if (!event.agent_name.empty()) {
        return event.agent_name;
    }
    if (!event.agent_id.empty()) {
        return event.agent_id;
    }
    if (!event.source.empty()) {
        return event.source;
    }
    return "agent";
}

static bool is_error_event(const AppAgentMonitor::AgentEvent& event)
{
    auto severity = lower_copy(event.severity);
    auto name     = lower_copy(event.event);
    return severity == "error" || severity == "critical" || name == "failed" || name == "failure" || name == "error" ||
           name == "critical";
}

static bool is_attention_event(const AppAgentMonitor::AgentEvent& event)
{
    auto severity = lower_copy(event.severity);
    auto name     = lower_copy(event.event);
    return severity == "attention" || name == "needs_input" || name == "approval_required" ||
           name == "action_required" || name == "input_required";
}

static bool is_done_event(const AppAgentMonitor::AgentEvent& event)
{
    auto severity = lower_copy(event.severity);
    auto name     = lower_copy(event.event);
    return severity == "success" || name == "done" || name == "completed" || name == "success";
}

static bool is_stackable_event(const AppAgentMonitor::AgentEvent& event)
{
    return is_attention_event(event) || is_error_event(event) || is_done_event(event);
}

static std::string compact_message(const AppAgentMonitor::AgentEvent& event)
{
    std::string prefix = agent_display_name(event);
    std::string msg    = event.message.empty() ? event.title : event.message;
    std::string out    = prefix + ": " + msg;
    return clipped(out, 120);
}

static avatar::Emotion emotion_for(const AppAgentMonitor::AgentEvent& event)
{
    if (is_error_event(event)) {
        return avatar::Emotion::Angry;
    }
    if (is_attention_event(event)) {
        return avatar::Emotion::Doubt;
    }
    if (is_done_event(event)) {
        return avatar::Emotion::Happy;
    }
    return avatar::Emotion::Doubt;
}

static uint32_t message_type_color_for(const AppAgentMonitor::AgentEvent& event)
{
    if (is_error_event(event)) {
        return 0xFF3344;
    }
    if (is_attention_event(event)) {
        return 0xFFB020;
    }
    if (is_done_event(event)) {
        return 0x33CC88;
    }
    return 0x66A6FF;
}

static uint32_t parse_hex_color(std::string color, uint32_t fallback)
{
    color = lower_copy(color);
    if (color.rfind("#", 0) == 0) {
        color = color.substr(1);
    } else if (color.rfind("0x", 0) == 0) {
        color = color.substr(2);
    }
    if (color.size() != 6) {
        return fallback;
    }

    uint32_t value = 0;
    for (char ch : color) {
        value <<= 4;
        if (ch >= '0' && ch <= '9') {
            value += static_cast<uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            value += static_cast<uint32_t>(10 + ch - 'a');
        } else {
            return fallback;
        }
    }
    return value;
}

static uint32_t deterministic_agent_color(const AppAgentMonitor::AgentEvent& event)
{
    static constexpr uint32_t palette[] = {
        0x4D96FF,
        0xFF8A3D,
        0xA66CFF,
        0x2EC4B6,
        0xF45B69,
        0xFFD166,
        0x9EE493,
        0xFF6EC7,
        0x66A6FF,
        0x8AC926,
    };

    std::string key = event.agent_id.empty() ? agent_display_name(event) : event.agent_id;
    key             = lower_copy(key);

    uint32_t hash = 2166136261u;
    for (unsigned char ch : key) {
        hash ^= ch;
        hash *= 16777619u;
    }
    return palette[hash % (sizeof(palette) / sizeof(palette[0]))];
}

static uint32_t agent_color_for(const AppAgentMonitor::AgentEvent& event)
{
    return parse_hex_color(event.agent_color, deterministic_agent_color(event));
}

static std::string event_label_for(const AppAgentMonitor::AgentEvent& event)
{
    if (is_error_event(event)) {
        return "ERROR";
    }
    if (is_attention_event(event)) {
        return "NEEDS INPUT";
    }
    if (is_done_event(event)) {
        return "DONE";
    }
    if (!event.event.empty()) {
        return clipped(upper_copy(event.event), 22);
    }
    return "NOTICE";
}

static std::string alert_message_for(const AppAgentMonitor::AgentEvent& event)
{
    if (!event.message.empty()) {
        return clipped(event.message, 140);
    }
    if (!event.title.empty()) {
        return clipped(event.title, 140);
    }
    return "Notification";
}

static std::string alert_meta_for(const AppAgentMonitor::AgentEvent& event)
{
    std::string meta = event.source.empty() ? "local" : event.source;
    if (!event.severity.empty()) {
        meta += " / " + event.severity;
    } else if (!event.event.empty()) {
        meta += " / " + event.event;
    }
    return clipped(meta, 42);
}

static int point_distance(const lv_point_t& a, const lv_point_t& b)
{
    return std::abs(static_cast<int>(a.x - b.x)) + std::abs(static_cast<int>(a.y - b.y));
}

class NeonPulseModifier : public Modifier {
public:
    NeonPulseModifier(uint32_t left_color, uint32_t right_color, uint32_t duration_ms = 1800, uint32_t interval_ms = 180)
        : _left_color(left_color), _right_color(right_color), _duration_ms(duration_ms), _interval_ms(interval_ms)
    {
    }

    void _update(Modifiable& stackchan) override
    {
        uint32_t now = GetHAL().millis();
        if (!_started) {
            _started   = true;
            _start_ms  = now;
            _next_tick = 0;
        }

        if (now - _start_ms >= _duration_ms) {
            stackchan.leftNeonLight().setColor(0x000000);
            stackchan.rightNeonLight().setColor(0x000000);
            requestDestroy();
            return;
        }

        if (now >= _next_tick) {
            _next_tick = now + _interval_ms;
            _on        = !_on;
            stackchan.leftNeonLight().setColor(_on ? _left_color : 0x000000);
            stackchan.rightNeonLight().setColor(_on ? _right_color : 0x000000);
        }
    }

private:
    uint32_t _left_color;
    uint32_t _right_color;
    uint32_t _duration_ms;
    uint32_t _interval_ms;
    uint32_t _start_ms  = 0;
    uint32_t _next_tick = 0;
    bool _started       = false;
    bool _on            = false;
};

class HeadShakeModifier : public Modifier {
public:
    HeadShakeModifier(uint32_t duration_ms = 1200, uint32_t interval_ms = 180, int amplitude = 220, int speed = 450,
                      uitk::Vector2i base = uitk::Vector2i(), bool use_fixed_base = false)
        : _duration_ms(duration_ms),
          _interval_ms(interval_ms),
          _amplitude(amplitude),
          _speed(speed),
          _use_fixed_base(use_fixed_base),
          _base(base)
    {
    }

    void _update(Modifiable& stackchan) override
    {
        auto& motion = stackchan.motion();
        uint32_t now = GetHAL().millis();
        if (!_started) {
            _started   = true;
            _start_ms  = now;
            _next_tick = 0;
            if (!_use_fixed_base) {
                _base = motion.getCurrentAngles();
            }
        }

        if (now - _start_ms >= _duration_ms) {
            motion.moveWithSpeed(_base.x, _base.y, _speed);
            requestDestroy();
            return;
        }

        if (now >= _next_tick) {
            _next_tick = now + _interval_ms;
            _direction = -_direction;
            motion.moveWithSpeed(_base.x + (_direction * _amplitude), _base.y, _speed);
        }
    }

private:
    uint32_t _duration_ms;
    uint32_t _interval_ms;
    int _amplitude;
    int _speed;
    uint32_t _start_ms  = 0;
    uint32_t _next_tick = 0;
    int _direction      = 1;
    bool _started       = false;
    bool _use_fixed_base = false;
    uitk::Vector2i _base;
};

class NodModifier : public Modifier {
public:
    NodModifier(uint32_t duration_ms = 1000, uint32_t interval_ms = 240, int amplitude = 130, int speed = 360,
                uitk::Vector2i base = uitk::Vector2i(), bool use_fixed_base = false)
        : _duration_ms(duration_ms),
          _interval_ms(interval_ms),
          _amplitude(amplitude),
          _speed(speed),
          _use_fixed_base(use_fixed_base),
          _base(base)
    {
    }

    void _update(Modifiable& stackchan) override
    {
        auto& motion = stackchan.motion();
        uint32_t now = GetHAL().millis();
        if (!_started) {
            _started   = true;
            _start_ms  = now;
            _next_tick = 0;
            if (!_use_fixed_base) {
                _base = motion.getCurrentAngles();
            }
        }

        if (now - _start_ms >= _duration_ms) {
            motion.moveWithSpeed(_base.x, _base.y, _speed);
            requestDestroy();
            return;
        }

        if (now >= _next_tick) {
            _next_tick = now + _interval_ms;
            _direction = -_direction;
            motion.moveWithSpeed(_base.x, _base.y + (_direction * _amplitude), _speed);
        }
    }

private:
    uint32_t _duration_ms;
    uint32_t _interval_ms;
    int _amplitude;
    int _speed;
    uint32_t _start_ms  = 0;
    uint32_t _next_tick = 0;
    int _direction      = 1;
    bool _started       = false;
    bool _use_fixed_base = false;
    uitk::Vector2i _base;
};

class MouthOpenModifier : public Modifier {
public:
    MouthOpenModifier(uint32_t duration_ms = 1800, int weight = 85) : _duration_ms(duration_ms), _weight(weight)
    {
    }

    void _update(Modifiable& stackchan) override
    {
        if (!stackchan.hasAvatar()) {
            requestDestroy();
            return;
        }

        uint32_t now = GetHAL().millis();
        auto& mouth  = stackchan.avatar().mouth();
        if (!_started) {
            _started     = true;
            _start_ms    = now;
            _prev_weight = mouth.getWeight();
            mouth.setWeight(_weight);
            return;
        }

        if (now - _start_ms >= _duration_ms) {
            mouth.setWeight(_prev_weight);
            requestDestroy();
        }
    }

private:
    uint32_t _duration_ms;
    int _weight;
    uint32_t _start_ms = 0;
    int _prev_weight   = 0;
    bool _started      = false;
};

AppAgentMonitor::AppAgentMonitor()
{
    setAppInfo().name = "AGENT.MONITOR";
    static auto icon  = assets::get_image("icon_bell.bin");
    setAppInfo().icon = (void*)&icon;
    static uint32_t theme_color = 0x66A6FF;
    setAppInfo().userData       = (void*)&theme_color;
}

AppAgentMonitor::~AppAgentMonitor() = default;

void AppAgentMonitor::onCreate()
{
    mclog::tagInfo(_tag, "on create");
    mclog::tagInfo(_tag, "build {}", GOOSEBERRY_AGENT_MONITOR_BUILD);
}

void AppAgentMonitor::onOpen()
{
    mclog::tagInfo(_tag, "on open");

    std::unique_ptr<view::LoadingPage> loading_page;
    {
        LvglLockGuard lock;
        loading_page = std::make_unique<view::LoadingPage>(0x66A6FF, 0x09213F);
    }

    GetHAL().startNetwork([&](std::string_view msg) {
        LvglLockGuard lock;
        loading_page->setMessage(msg);
    });

    {
        LvglLockGuard lock;
        loading_page.reset();

        auto avatar = std::make_unique<avatar::DefaultAvatar>();
        avatar->init(lv_screen_active());
        GetStackChan().attachAvatar(std::move(avatar));
        GetStackChan().clearModifiers();
        GetStackChan().addModifier(std::make_unique<BreathModifier>());
        GetStackChan().addModifier(std::make_unique<BlinkModifier>());

        view::create_home_indicator([&]() { close(); }, 0xA9CBFF, 0x09213F);
        view::create_status_bar(0xA9CBFF, 0x09213F);
        create_alert_view();

        _home_angles              = GetStackChan().motion().getCurrentAngles();
        _movement_home_angles     = _home_angles;
        _has_home_angles          = true;
        _has_movement_home_angles = true;
    }

    _head_touch_connection = GetHAL().onHeadPetGesture.connect([this](HeadPetGesture gesture) {
        std::lock_guard<std::mutex> lock(_mutex);
        _gesture_queue.push(gesture);
    });

    set_status_speech("Agent monitor starting...");
    connect_bridge();
}

void AppAgentMonitor::onRunning()
{
    if (!_is_connected && GetHAL().millis() - _last_reconnect_attempt > 5000) {
        connect_bridge();
    }

    process_messages();
    process_head_gestures();
    process_hold_timers();
    process_screen_touch();
    process_camera_stream();

    {
        LvglLockGuard lock;
        GetStackChan().update();
        update_alert_view();
        view::update_home_indicator();
        view::update_status_bar();
    }
}

void AppAgentMonitor::onClose()
{
    mclog::tagInfo(_tag, "on close");

    {
        std::lock_guard<std::mutex> lock(_mutex);
        std::queue<std::string> empty;
        _message_queue.swap(empty);
        std::queue<HeadPetGesture> empty_gestures;
        _gesture_queue.swap(empty_gestures);
    }

    _websocket.reset();
    _is_connected = false;
    _camera_stream_enabled = false;
    _frame_upload_active = false;
    join_camera_upload_thread();
    _top_is_pressed = false;
    _screen_is_pressed = false;
    _clear_confirm_visible = false;
    if (_head_touch_connection >= 0) {
        GetHAL().onHeadPetGesture.disconnect(_head_touch_connection);
        _head_touch_connection = -1;
    }

    LvglLockGuard lock;
    GetStackChan().leftNeonLight().setColor(0x000000);
    GetStackChan().rightNeonLight().setColor(0x000000);
    destroy_alert_view();
    GetStackChan().resetAvatar();
    view::destroy_home_indicator();
    view::destroy_status_bar();
}

void AppAgentMonitor::connect_bridge()
{
    _last_reconnect_attempt = GetHAL().millis();
    _is_connected           = false;

    auto& board  = Board::GetInstance();
    auto network = board.GetNetwork();
    _websocket   = network->CreateWebSocket(1);

    if (!_websocket) {
        mclog::tagError(_tag, "failed to create websocket");
        set_status_speech("Bridge socket failed");
        return;
    }

    std::string token = CONFIG_GOOSEBERRY_BRIDGE_TOKEN;
    std::string url   = CONFIG_GOOSEBERRY_BRIDGE_URL;

    if (!token.empty()) {
        _websocket->SetHeader("Authorization", ("Bearer " + token).c_str());
    }

    _websocket->OnConnected([this]() {
        mclog::tagInfo(_tag, "connected to bridge");
        _is_connected = true;
        set_status_speech("Bridge connected");
    });

    _websocket->OnDisconnected([this]() {
        mclog::tagWarn(_tag, "bridge disconnected");
        _is_connected = false;
        set_status_speech("Bridge disconnected");
    });

    _websocket->OnData([this](const char* data, size_t len, bool binary) {
        if (binary || data == nullptr || len == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(_mutex);
        _message_queue.push(std::string(data, data + len));
    });

    mclog::tagInfo(_tag, "connecting to {}", CONFIG_GOOSEBERRY_BRIDGE_URL);
    set_status_speech("Connecting to bridge...");
    if (!_websocket->Connect(url.c_str())) {
        mclog::tagError(_tag, "failed to connect bridge");
        set_status_speech("Bridge connect failed");
    }
}

void AppAgentMonitor::process_messages()
{
    std::vector<std::string> messages;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        while (!_message_queue.empty()) {
            messages.push_back(std::move(_message_queue.front()));
            _message_queue.pop();
        }
    }

    for (const auto& msg : messages) {
        process_bridge_message(msg);
    }
}

void AppAgentMonitor::process_bridge_message(const std::string& msg)
{
    ArduinoJson::JsonDocument doc;
    auto error = ArduinoJson::deserializeJson(doc, msg);
    if (error) {
        mclog::tagError(_tag, "bridge json parse failed: {}", error.c_str());
        return;
    }

    if (doc["kind"].is<std::string>() && doc["kind"].as<std::string>() == "bridge_config") {
        _camera_stream_enabled = doc["tracking"].is<bool>() && doc["tracking"].as<bool>();
        mclog::tagInfo(_tag, "bridge head tracking config: {}", _camera_stream_enabled ? "enabled" : "disabled");
        return;
    }

    if (doc["kind"].is<std::string>() && doc["kind"].as<std::string>() == "tracking") {
        TrackingCommand command;
        if (doc["command"].is<std::string>()) {
            command.command = doc["command"].as<std::string>();
        }
        if (doc["x"].is<float>()) {
            command.x = doc["x"].as<float>();
        }
        if (doc["y"].is<float>()) {
            command.y = doc["y"].as<float>();
        }
        if (doc["confidence"].is<float>()) {
            command.confidence = doc["confidence"].as<float>();
        }
        if (doc["speed"].is<int>()) {
            command.speed = doc["speed"].as<int>();
        }
        handle_tracking_command(command);
        return;
    }

    AgentEvent event;
    if (doc["id"].is<std::string>()) {
        event.id = doc["id"].as<std::string>();
    }
    if (doc["source"].is<std::string>()) {
        event.source = doc["source"].as<std::string>();
    }
    if (doc["agent_id"].is<std::string>()) {
        event.agent_id = doc["agent_id"].as<std::string>();
    }
    if (doc["agent_name"].is<std::string>()) {
        event.agent_name = doc["agent_name"].as<std::string>();
    }
    if (doc["agent_color"].is<std::string>()) {
        event.agent_color = doc["agent_color"].as<std::string>();
    }
    if (doc["event"].is<std::string>()) {
        event.event = doc["event"].as<std::string>();
    }
    if (doc["title"].is<std::string>()) {
        event.title = doc["title"].as<std::string>();
    }
    if (doc["message"].is<std::string>()) {
        event.message = doc["message"].as<std::string>();
    }
    if (doc["severity"].is<std::string>()) {
        event.severity = doc["severity"].as<std::string>();
    }

    if (event.message.empty() && event.title.empty()) {
        mclog::tagWarn(_tag, "ignoring empty event");
        return;
    }
    handle_event(event);
}

void AppAgentMonitor::handle_event(const AgentEvent& event)
{
    mclog::tagInfo(_tag, "event {} / {} / {} / {}", event.source, agent_display_name(event), event.event, event.severity);

    if (is_stackable_event(event)) {
        _notification_stack.insert(_notification_stack.begin(), event);
        if (_notification_stack.size() > 12) {
            _notification_stack.pop_back();
        }
        _active_notification_index = 0;
    }

    present_event(event, false);
}

void AppAgentMonitor::present_event(const AgentEvent& event, bool from_stack)
{
    LvglLockGuard lock;

    auto& stackchan = GetStackChan();
    auto speech     = compact_message(event);
    stackchan.addModifier(std::make_unique<TimedSpeechModifier>(speech, 8000));
    stackchan.addModifier(std::make_unique<SpeakingModifier>(2500, 160, false));
    stackchan.addModifier(std::make_unique<TimedEmotionModifier>(emotion_for(event), 5000));
    if (!is_attention_event(event) && !is_error_event(event) && !is_done_event(event)) {
        stackchan.addModifier(std::make_unique<MouthOpenModifier>());
    }

    auto type_color  = message_type_color_for(event);
    auto agent_color = agent_color_for(event);
    show_alert(event, type_color, agent_color);

    stackchan.leftNeonLight().setColor(type_color);
    stackchan.rightNeonLight().setColor(agent_color);
    stackchan.addModifier(std::make_unique<NeonPulseModifier>(type_color, agent_color));

    if (!movement_allowed() || from_stack) {
        return;
    }
    auto base = movement_home();
    if (is_done_event(event)) {
        stackchan.addModifier(std::make_unique<NodModifier>(1000, 240, 130, 360, base, true));
    } else if (is_error_event(event)) {
        stackchan.addModifier(std::make_unique<HeadShakeModifier>(700, 100, 180, 700, base, true));
    } else if (is_attention_event(event)) {
        stackchan.addModifier(std::make_unique<HeadShakeModifier>(1200, 180, 220, 450, base, true));
    }
}

void AppAgentMonitor::process_head_gestures()
{
    std::vector<HeadPetGesture> gestures;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        while (!_gesture_queue.empty()) {
            gestures.push_back(_gesture_queue.front());
            _gesture_queue.pop();
        }
    }

    for (auto gesture : gestures) {
        process_head_gesture(gesture);
    }
}

void AppAgentMonitor::process_head_gesture(HeadPetGesture gesture)
{
    uint32_t now = GetHAL().millis();

    switch (gesture) {
        case HeadPetGesture::Press:
            _top_is_pressed = true;
            _top_press_tick = now;
            _pending_swipe = HeadPetGesture::None;
            _clear_hold_fired = false;
            _pet_hold_fired = false;
            break;
        case HeadPetGesture::SwipeForward:
            if (_clear_confirm_visible) {
                cancel_clear_confirmation();
                break;
            }
            _pending_swipe = HeadPetGesture::SwipeForward;
            break;
        case HeadPetGesture::SwipeBackward:
            if (_clear_confirm_visible) {
                cancel_clear_confirmation();
                break;
            }
            _pending_swipe = HeadPetGesture::SwipeBackward;
            break;
        case HeadPetGesture::Release:
        {
            uint32_t hold_ms = (_top_is_pressed && _top_press_tick != 0) ? (now - _top_press_tick) : 0;
            _top_is_pressed = false;
            _top_press_tick = 0;

            if (_clear_confirm_visible) {
                if (_clear_hold_fired) {
                    _clear_hold_fired = false;
                    _last_confirm_top_release_tick = 0;
                    break;
                }
                if (hold_ms <= SCREEN_TAP_MAX_MS) {
                    if (_last_confirm_top_release_tick != 0 && now - _last_confirm_top_release_tick <= DOUBLE_TAP_MS) {
                        confirm_clear_notifications();
                    } else {
                        _last_confirm_top_release_tick = now;
                    }
                } else {
                    cancel_clear_confirmation();
                }
                break;
            }

            if (_clear_hold_fired || _pet_hold_fired) {
                _clear_hold_fired = false;
                _pet_hold_fired = false;
                _pending_swipe = HeadPetGesture::None;
                _last_top_release_tick = 0;
                break;
            }

            if (_pending_swipe != HeadPetGesture::None) {
                auto swipe = _pending_swipe;
                _pending_swipe = HeadPetGesture::None;
                _last_top_release_tick = 0;
                if (hold_ms <= SWIPE_MAX_HOLD_MS) {
                    if (swipe == HeadPetGesture::SwipeForward) {
                        show_next_notification();
                    } else {
                        cycle_motion_mode();
                    }
                }
                break;
            }

            if (_last_top_release_tick != 0 && now - _last_top_release_tick <= DOUBLE_TAP_MS) {
                _last_top_release_tick = 0;
                reset_tracking_to_home();
            } else {
                _last_top_release_tick = now;
            }
            break;
        }
        default:
            break;
    }
}

void AppAgentMonitor::process_hold_timers()
{
    if (!_top_is_pressed || _top_press_tick == 0) {
        return;
    }

    uint32_t now = GetHAL().millis();
    uint32_t hold_ms = now - _top_press_tick;

    if (!_clear_confirm_visible && has_clearable_notifications() && !_clear_hold_fired && hold_ms >= CLEAR_HOLD_MS) {
        _clear_hold_fired = true;
        _pending_swipe = HeadPetGesture::None;
        show_clear_confirmation("top");
        return;
    }

    if (!_clear_confirm_visible && !has_clearable_notifications() && !_pet_hold_fired && hold_ms >= PET_HOLD_MS) {
        _pet_hold_fired = true;
        _pending_swipe = HeadPetGesture::None;
        show_pet_reaction();
    }
}

void AppAgentMonitor::process_screen_touch()
{
    lv_indev_t* indev = GetHAL().lvTouchpad;
    if (indev == nullptr) {
        return;
    }

    uint32_t now = GetHAL().millis();
    lv_indev_state_t state = lv_indev_get_state(indev);
    lv_point_t point;
    lv_indev_get_point(indev, &point);

    if (_clear_confirm_visible && static_cast<int32_t>(now - _clear_confirm_until_tick) >= 0) {
        cancel_clear_confirmation();
        return;
    }

    if (state == LV_INDEV_STATE_PR && !_screen_is_pressed) {
        _screen_is_pressed = true;
        _screen_press_tick = now;
        _screen_press_point = point;
        _screen_hold_fired = false;
        _screen_moved = false;
        return;
    }

    if (state == LV_INDEV_STATE_PR && _screen_is_pressed) {
        if (point_distance(point, _screen_press_point) > SCREEN_DRAG_CANCEL_PX) {
            _screen_moved = true;
            if (_clear_confirm_visible) {
                cancel_clear_confirmation();
            }
            return;
        }

        if (!_clear_confirm_visible && has_clearable_notifications() && !_screen_hold_fired &&
            now - _screen_press_tick >= CLEAR_HOLD_MS) {
            _screen_hold_fired = true;
            show_clear_confirmation("screen");
        }
        return;
    }

    if (state == LV_INDEV_STATE_REL && _screen_is_pressed) {
        uint32_t hold_ms = now - _screen_press_tick;
        _screen_is_pressed = false;

        if (_clear_confirm_visible) {
            if (_screen_hold_fired) {
                _screen_hold_fired = false;
                _last_confirm_screen_release_tick = 0;
                return;
            }
            if (!_screen_moved && hold_ms <= SCREEN_TAP_MAX_MS) {
                if (_last_confirm_screen_release_tick != 0 && now - _last_confirm_screen_release_tick <= DOUBLE_TAP_MS) {
                    confirm_clear_notifications();
                } else {
                    _last_confirm_screen_release_tick = now;
                }
            } else {
                cancel_clear_confirmation();
            }
        }
    }
}

void AppAgentMonitor::join_camera_upload_thread()
{
    if (_frame_upload_thread.joinable()) {
        _frame_upload_thread.join();
    }
}

void AppAgentMonitor::process_camera_stream()
{
    if (_frame_upload_thread.joinable() && !_frame_upload_active.load()) {
        _frame_upload_thread.join();
    }

    if (!camera_stream_allowed() || _frame_upload_active.load()) {
        return;
    }

    uint32_t now = GetHAL().millis();
    if (static_cast<int32_t>(now - _next_frame_upload_tick) < 0) {
        return;
    }
    _next_frame_upload_tick = now + CAMERA_FRAME_INTERVAL_MS;

    _frame_upload_active = true;
    _frame_upload_thread = std::thread([this]() {
        send_camera_frame();
        _frame_upload_active = false;
    });
}

void AppAgentMonitor::send_camera_frame()
{
    auto camera = dynamic_cast<StackChanCamera*>(Board::GetInstance().GetCamera());
    if (camera == nullptr) {
        mclog::tagWarn(_tag, "camera stream unavailable");
        return;
    }

    if (!camera->StreamCaptures()) {
        mclog::tagWarn(_tag, "camera frame capture failed");
        return;
    }

    const uint8_t* frame_data = camera->GetFrameData();
    size_t frame_size = camera->GetFrameSize();
    int width = camera->GetFrameWidth();
    int height = camera->GetFrameHeight();
    int format = camera->GetFrameFormat();
    if (frame_data == nullptr || frame_size == 0 || width <= 0 || height <= 0) {
        mclog::tagWarn(_tag, "camera frame empty");
        return;
    }

    uint8_t* jpeg_data = nullptr;
    size_t jpeg_len = 0;
    bool encoded = image_to_jpeg((uint8_t*)frame_data, frame_size, width, height, (v4l2_pix_fmt_t)format,
                                 CAMERA_FRAME_JPEG_QUALITY, &jpeg_data, &jpeg_len);
    if (!encoded || jpeg_data == nullptr || jpeg_len == 0) {
        mclog::tagWarn(_tag, "camera jpeg encode failed");
        if (jpeg_data != nullptr) {
            free(jpeg_data);
        }
        return;
    }

    if (jpeg_len > CAMERA_FRAME_MAX_WS_BYTES) {
        mclog::tagWarn(_tag, "camera jpeg too large for websocket: {}", jpeg_len);
        free(jpeg_data);
        return;
    }

    bool sent = _websocket && _is_connected && _websocket->Send(jpeg_data, jpeg_len, true);
    free(jpeg_data);

    if (!sent) {
        mclog::tagWarn(_tag, "camera frame websocket send failed");
    }
}

void AppAgentMonitor::show_next_notification()
{
    if (_notification_stack.empty()) {
        set_status_speech("No stacked alerts");
        return;
    }

    _active_notification_index = (_active_notification_index + 1) % _notification_stack.size();
    present_event(_notification_stack[_active_notification_index], true);
}

void AppAgentMonitor::show_clear_confirmation(std::string_view source)
{
    if (!has_clearable_notifications()) {
        return;
    }

    {
        LvglLockGuard lock;
        if (_clear_confirm_panel == nullptr) {
            _clear_confirm_panel = lv_obj_create(lv_screen_active());
            lv_obj_set_size(_clear_confirm_panel, lv_pct(100), lv_pct(100));
            lv_obj_align(_clear_confirm_panel, LV_ALIGN_CENTER, 0, 0);
            lv_obj_set_style_radius(_clear_confirm_panel, 0, 0);
            lv_obj_set_style_border_width(_clear_confirm_panel, 0, 0);
            lv_obj_set_style_pad_all(_clear_confirm_panel, 0, 0);
            lv_obj_set_style_bg_opa(_clear_confirm_panel, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(_clear_confirm_panel, lv_color_hex(0x050A12), 0);
            lv_obj_remove_flag(_clear_confirm_panel, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(_clear_confirm_panel, LV_OBJ_FLAG_HIDDEN);

            _clear_confirm_title = lv_label_create(_clear_confirm_panel);
            lv_obj_set_width(_clear_confirm_title, 276);
            lv_label_set_long_mode(_clear_confirm_title, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_align(_clear_confirm_title, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(_clear_confirm_title, &MontserratSemiBold26, 0);
            lv_obj_set_style_text_color(_clear_confirm_title, lv_color_hex(0xFFFFFF), 0);
            lv_label_set_text(_clear_confirm_title, "Clear notifications?");
            lv_obj_align(_clear_confirm_title, LV_ALIGN_CENTER, 0, -24);

            _clear_confirm_hint = lv_label_create(_clear_confirm_panel);
            lv_obj_set_width(_clear_confirm_hint, 260);
            lv_label_set_long_mode(_clear_confirm_hint, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_align(_clear_confirm_hint, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(_clear_confirm_hint, &lv_font_montserrat_16, 0);
            lv_obj_set_style_text_color(_clear_confirm_hint, lv_color_hex(0xA9CBFF), 0);
            lv_label_set_text(_clear_confirm_hint, "Double tap to confirm");
            lv_obj_align(_clear_confirm_hint, LV_ALIGN_CENTER, 0, 30);
        }

        lv_obj_remove_flag(_clear_confirm_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(_clear_confirm_panel);
    }

    _clear_confirm_visible = true;
    _clear_confirm_until_tick = GetHAL().millis() + CONFIRM_TIMEOUT_MS;
    _last_confirm_top_release_tick = 0;
    _last_confirm_screen_release_tick = 0;

    mclog::tagInfo(_tag, "clear confirmation requested from {}", source);
}

void AppAgentMonitor::cancel_clear_confirmation()
{
    if (!_clear_confirm_visible) {
        return;
    }

    {
        LvglLockGuard lock;
        hide_clear_confirmation_locked();
    }
    set_status_speech("Clear cancelled");
}

void AppAgentMonitor::confirm_clear_notifications()
{
    if (!_clear_confirm_visible) {
        return;
    }
    clear_notification_stack();
}

void AppAgentMonitor::hide_clear_confirmation_locked()
{
    if (_clear_confirm_panel != nullptr) {
        lv_obj_add_flag(_clear_confirm_panel, LV_OBJ_FLAG_HIDDEN);
    }
    _clear_confirm_visible = false;
    _clear_confirm_until_tick = 0;
    _last_confirm_top_release_tick = 0;
    _last_confirm_screen_release_tick = 0;
}

void AppAgentMonitor::clear_notification_stack()
{
    _notification_stack.clear();
    _active_notification_index = 0;

    {
        LvglLockGuard lock;
        hide_clear_confirmation_locked();
        if (_alert_panel != nullptr) {
            lv_obj_add_flag(_alert_panel, LV_OBJ_FLAG_HIDDEN);
        }
        _alert_visible = false;
        GetStackChan().leftNeonLight().setColor(0x000000);
        GetStackChan().rightNeonLight().setColor(0x000000);
        if (GetStackChan().hasAvatar()) {
            GetStackChan().avatar().clearSpeech();
        }
    }
    set_status_speech("Alerts cleared");
}

void AppAgentMonitor::cycle_motion_mode()
{
    switch (_motion_mode) {
        case MotionMode::NoHeadTracking:
            _motion_mode = MotionMode::Normal;
            break;
        case MotionMode::Normal:
            _motion_mode = MotionMode::Quiet;
            break;
        case MotionMode::Quiet:
            _motion_mode = MotionMode::NoHeadTracking;
            break;
    }

    if (_motion_mode == MotionMode::Quiet) {
        LvglLockGuard lock;
        GetStackChan().motion().stop();
    }

    std::string msg = "Mode: " + mode_label();
    set_status_speech(msg);
    send_bridge_status("mode_changed");
}

void AppAgentMonitor::reset_tracking_to_home()
{
    _tracking_suppressed_until = GetHAL().millis() + 3500;
    if (_has_home_angles) {
        _movement_home_angles = _home_angles;
        _has_movement_home_angles = true;
    }
    if (_has_home_angles && movement_allowed()) {
        LvglLockGuard lock;
        GetStackChan().motion().moveWithSpeed(_home_angles.x, _home_angles.y, 220);
    }
    set_status_speech("Tracking reset");
    send_bridge_status("tracking_reset");
}

void AppAgentMonitor::show_pet_reaction()
{
    LvglLockGuard lock;
    if (!GetStackChan().hasAvatar()) {
        return;
    }

    auto& stackchan = GetStackChan();
    auto& face      = stackchan.avatar();
    stackchan.addModifier(std::make_unique<TimedEmotionModifier>(avatar::Emotion::Happy, 3000));
    face.addDecorator(std::make_unique<avatar::HeartDecorator>(lv_screen_active(), 2200, 420));
    face.addDecorator(std::make_unique<avatar::ShyDecorator>(lv_screen_active(), 2200));
}

void AppAgentMonitor::handle_tracking_command(const TrackingCommand& command)
{
    auto cmd = lower_copy(command.command);
    if (cmd == "home") {
        reset_tracking_to_home();
        return;
    }
    if (cmd != "look_at") {
        return;
    }
    if (!tracking_allowed() || _alert_visible) {
        return;
    }
    if (static_cast<int32_t>(GetHAL().millis() - _tracking_suppressed_until) < 0) {
        return;
    }
    if (command.confidence < TRACKING_MIN_CONFIDENCE) {
        return;
    }

    float x = std::max(-1.0f, std::min(1.0f, command.x));
    float y = std::max(-1.0f, std::min(1.0f, command.y));
    int speed = std::max(80, std::min(600, command.speed));

    LvglLockGuard lock;
    auto& motion = GetStackChan().motion();
    auto yaw_limit = motion.yawServo().getAngleLimit();
    auto pitch_limit = motion.pitchServo().getAngleLimit();
    int yaw_angle = uitk::map_range(x, -1.0f, 1.0f, static_cast<float>(yaw_limit.x), static_cast<float>(yaw_limit.y));
    int pitch_angle =
        uitk::map_range(y, -1.0f, 1.0f, static_cast<float>(pitch_limit.x), static_cast<float>(pitch_limit.y));
    _movement_home_angles = uitk::Vector2i(yaw_angle, pitch_angle);
    _has_movement_home_angles = true;
    motion.moveWithSpeed(yaw_angle, pitch_angle, speed);
}

void AppAgentMonitor::send_bridge_status(std::string_view event_name)
{
    if (!_websocket || !_is_connected) {
        return;
    }

    char buffer[160];
    std::snprintf(buffer, sizeof(buffer), "{\"kind\":\"client\",\"event\":\"%.*s\",\"mode\":\"%s\"}",
                  static_cast<int>(event_name.size()), event_name.data(), mode_label().c_str());
    _websocket->Send(buffer);
}

bool AppAgentMonitor::movement_allowed() const
{
    return _motion_mode != MotionMode::Quiet;
}

bool AppAgentMonitor::tracking_allowed() const
{
    return _motion_mode == MotionMode::Normal && movement_allowed();
}

bool AppAgentMonitor::camera_stream_allowed() const
{
    return _is_connected && _camera_stream_enabled && tracking_allowed() && !_alert_visible && !_clear_confirm_visible;
}

bool AppAgentMonitor::has_clearable_notifications() const
{
    return _alert_visible || !_notification_stack.empty();
}

uitk::Vector2i AppAgentMonitor::movement_home() const
{
    if (_has_movement_home_angles) {
        return _movement_home_angles;
    }
    if (_has_home_angles) {
        return _home_angles;
    }
    return uitk::Vector2i();
}

std::string AppAgentMonitor::mode_label() const
{
    switch (_motion_mode) {
        case MotionMode::Normal:
            return "normal";
        case MotionMode::NoHeadTracking:
            return "no head tracking";
        case MotionMode::Quiet:
            return "quiet";
    }
    return "normal";
}

void AppAgentMonitor::create_alert_view()
{
    if (_alert_panel != nullptr) {
        return;
    }

    _alert_panel = lv_obj_create(lv_screen_active());
    lv_obj_set_size(_alert_panel, lv_pct(100), lv_pct(100));
    lv_obj_align(_alert_panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(_alert_panel, 0, 0);
    lv_obj_set_style_border_width(_alert_panel, 0, 0);
    lv_obj_set_style_pad_all(_alert_panel, 0, 0);
    lv_obj_set_style_bg_opa(_alert_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(_alert_panel, lv_color_hex(0x07111F), 0);
    lv_obj_remove_flag(_alert_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_alert_panel, LV_OBJ_FLAG_HIDDEN);

    _alert_type_bar = lv_obj_create(_alert_panel);
    lv_obj_set_size(_alert_type_bar, 14, lv_pct(100));
    lv_obj_align(_alert_type_bar, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(_alert_type_bar, 0, 0);
    lv_obj_set_style_border_width(_alert_type_bar, 0, 0);
    lv_obj_set_style_pad_all(_alert_type_bar, 0, 0);
    lv_obj_remove_flag(_alert_type_bar, LV_OBJ_FLAG_SCROLLABLE);

    _alert_agent_bar = lv_obj_create(_alert_panel);
    lv_obj_set_size(_alert_agent_bar, 14, lv_pct(100));
    lv_obj_align(_alert_agent_bar, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_radius(_alert_agent_bar, 0, 0);
    lv_obj_set_style_border_width(_alert_agent_bar, 0, 0);
    lv_obj_set_style_pad_all(_alert_agent_bar, 0, 0);
    lv_obj_remove_flag(_alert_agent_bar, LV_OBJ_FLAG_SCROLLABLE);

    auto create_label = [this](const lv_font_t* font, uint32_t color, int y, int width) {
        auto label = lv_label_create(_alert_panel);
        lv_obj_set_width(label, width);
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(label, font, 0);
        lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
        lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
        return label;
    };

    _alert_agent   = create_label(&MontserratSemiBold26, 0xFFFFFF, 28, 284);
    _alert_event   = create_label(&lv_font_montserrat_24, 0xFFB020, 72, 270);
    _alert_message = create_label(&lv_font_montserrat_16, 0xE9F1FF, 122, 270);
    _alert_meta    = create_label(&lv_font_montserrat_16, 0x8FA4C2, 207, 270);
}

void AppAgentMonitor::destroy_alert_view()
{
    if (_clear_confirm_panel != nullptr) {
        lv_obj_del(_clear_confirm_panel);
        _clear_confirm_panel = nullptr;
        _clear_confirm_title = nullptr;
        _clear_confirm_hint  = nullptr;
        _clear_confirm_visible = false;
    }

    if (_alert_panel == nullptr) {
        return;
    }
    lv_obj_del(_alert_panel);
    _alert_panel     = nullptr;
    _alert_type_bar  = nullptr;
    _alert_agent_bar = nullptr;
    _alert_agent     = nullptr;
    _alert_event     = nullptr;
    _alert_message   = nullptr;
    _alert_meta      = nullptr;
    _alert_visible   = false;
}

void AppAgentMonitor::show_alert(const AgentEvent& event, uint32_t type_color, uint32_t agent_color)
{
    create_alert_view();
    if (_alert_panel == nullptr) {
        return;
    }
    if (_clear_confirm_visible) {
        hide_clear_confirmation_locked();
    }

    auto agent = clipped(agent_display_name(event), 26);
    auto label = event_label_for(event);
    auto msg   = alert_message_for(event);
    auto meta  = alert_meta_for(event);
    if (is_stackable_event(event) && !_notification_stack.empty()) {
        meta += " / ";
        meta += std::to_string(_active_notification_index + 1);
        meta += "/";
        meta += std::to_string(_notification_stack.size());
    }
    if (_motion_mode != MotionMode::Normal) {
        meta += " / ";
        meta += mode_label();
    }
    meta = clipped(meta, 64);

    lv_obj_set_style_bg_color(_alert_type_bar, lv_color_hex(type_color), 0);
    lv_obj_set_style_bg_color(_alert_agent_bar, lv_color_hex(agent_color), 0);
    lv_obj_set_style_text_color(_alert_agent, lv_color_hex(agent_color), 0);
    lv_obj_set_style_text_color(_alert_event, lv_color_hex(type_color), 0);
    lv_label_set_text(_alert_agent, agent.c_str());
    lv_label_set_text(_alert_event, label.c_str());
    lv_label_set_text(_alert_message, msg.c_str());
    lv_label_set_text(_alert_meta, meta.c_str());

    lv_obj_remove_flag(_alert_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_alert_panel);
    _alert_visible    = true;
    _alert_until_tick = GetHAL().millis() + 12000;
}

void AppAgentMonitor::update_alert_view()
{
    if (!_alert_visible || _alert_panel == nullptr) {
        return;
    }
    if (static_cast<int32_t>(GetHAL().millis() - _alert_until_tick) >= 0) {
        lv_obj_add_flag(_alert_panel, LV_OBJ_FLAG_HIDDEN);
        _alert_visible = false;
    }
}

void AppAgentMonitor::set_status_speech(std::string_view message)
{
    if (GetHAL().millis() - _last_status_tick < 1000) {
        return;
    }
    _last_status_tick = GetHAL().millis();

    LvglLockGuard lock;
    if (!GetStackChan().hasAvatar()) {
        return;
    }
    GetStackChan().addModifier(std::make_unique<TimedSpeechModifier>(message, 2500));
}
