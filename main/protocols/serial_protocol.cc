#include "soc/soc_caps.h"

#if !SOC_USB_SERIAL_JTAG_SUPPORTED

// Targets without the USB Serial/JTAG peripheral still compile this file (SOURCES are
// shared across boards); it simply defines nothing, and CONFIG_USE_SERIAL_PROTOCOL is
// only enabled on boards that have the peripheral.

#else

#include "serial_protocol.h"

#include "audio_service.h"
#include "system_info.h"

#include <driver/usb_serial_jtag.h>
#include <esp_err.h>
#include <esp_log.h>

#include <cstdio>

#include <cJSON.h>
#include <cstring>

#include "assets/lang_config.h"

#define TAG "Serial"

namespace {
constexpr uint8_t kSlipEnd = 0xC0;
constexpr uint8_t kSlipEsc = 0xDB;
constexpr uint8_t kSlipEscEnd = 0xDC;
constexpr uint8_t kSlipEscEsc = 0xDD;
}  // namespace

SerialProtocol::SerialProtocol() {
    event_group_handle_ = xEventGroupCreate();
    last_incoming_time_ = std::chrono::steady_clock::now();
}

SerialProtocol::~SerialProtocol() {
    running_ = false;
    // The reader polls at 100 ms, but a stalled WriteFrame can hold it for seconds. Wait
    // for it to actually leave before deleting the event group it touches (review m-6).
    for (int i = 0; i < 20 && read_task_ != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (read_task_ != nullptr) {
        // Leaking the group and the driver beats a use-after-free during teardown.
        ESP_LOGW(TAG, "reader task did not stop; skipping teardown");
        return;
    }
    if (driver_owned_) {
        usb_serial_jtag_driver_uninstall();
    }
    if (event_group_handle_ != nullptr) {
        vEventGroupDelete(event_group_handle_);
    }
}

std::recursive_mutex SerialProtocol::write_mutex_;

int SerialProtocol::LogVprintfHook(const char* format, va_list args) {
    // ESP_LOG output used to race WriteFrame on the shared USB Serial/JTAG endpoint:
    // a log write landing between two chunks of the same frame splices its bytes into
    // the payload. The corrupted MCP tools/list response and the garbled audio proved
    // it in the field (2026-12-07). Every log line now goes out under write_mutex_.
    char text[512];
    int n = vsnprintf(text, sizeof(text), format, args);
    if (n <= 0) {
        return n;
    }
    // vsnprintf returns the length it *would* have written, which exceeds sizeof(text)
    // on a long log line. Clamp before indexing, or the loop reads past the stack array
    // and ships stack bytes (with stray 0xC0) to the relay (review M-1).
    int len = n < (int)sizeof(text) ? n : (int)sizeof(text) - 1;
    // Match the console's ONLCR translation so the relay still sees \r\n line ends.
    char out[768];
    size_t out_len = 0;
    for (int i = 0; i < len && out_len + 2 <= sizeof(out); ++i) {
        if (text[i] == '\n') {
            out[out_len++] = '\r';
            out[out_len++] = '\n';
        } else {
            out[out_len++] = text[i];
        }
    }
    std::lock_guard<std::recursive_mutex> lock(write_mutex_);
    size_t written = 0;
    while (written < out_len) {
        int w = usb_serial_jtag_write_bytes(out + written, out_len - written,
                                            pdMS_TO_TICKS(100));
        if (w <= 0) {
            break;  // Drop the rest of the line rather than stall the logging task.
        }
        written += static_cast<size_t>(w);
    }
    return n;
}

bool SerialProtocol::Start() {
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t config = {
            .tx_buffer_size = 4096,
            .rx_buffer_size = 16384,
        };
        esp_err_t err = usb_serial_jtag_driver_install(&config);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "usb_serial_jtag_driver_install failed: %s", esp_err_to_name(err));
            SetError(Lang::Strings::SERVER_ERROR);
            return false;
        }
        driver_owned_ = true;
    } else {
        // The USB Serial/JTAG console already installed the driver; reuse it so device
        // logs and SLIP frames still share the port the way the relay expects.
        ESP_LOGI(TAG, "reusing the USB Serial/JTAG driver installed by the console");
    }

    // From here on, log writes and frame writes serialise on write_mutex_.
    esp_log_set_vprintf(&SerialProtocol::LogVprintfHook);

    running_ = true;
    ResetDecoder();
    BaseType_t created = xTaskCreate(
        [](void* arg) {
            static_cast<SerialProtocol*>(arg)->ReadLoop();
            vTaskDelete(nullptr);
        },
        "serial_protocol", 4096, this, 5, &read_task_);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "failed to create the serial reader task");
        running_ = false;
        read_task_ = nullptr;
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }

    ESP_LOGI(TAG, "serial protocol started");

    // Announce the link at boot instead of waiting for the first wake word. Reminders
    // are pushed to a device that already holds a session; without this the board is
    // only registered while someone is talking to it.
    last_hello_ = std::chrono::steady_clock::now();
    WriteFrame(kTypeHello, GetLinkHelloMessage());
    return true;
}

bool SerialProtocol::SendText(const std::string& text) {
    if (!WriteFrame(kTypeText, text)) {
        ESP_LOGE(TAG, "failed to send text (%u bytes)", (unsigned)text.size());
        SetError(Lang::Strings::SERVER_ERROR);
        return false;
    }
    return true;
}

bool SerialProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (packet == nullptr || packet->payload.empty()) {
        return false;
    }
    return WriteFrame(kTypeBinary, packet->payload.data(), packet->payload.size());
}

bool SerialProtocol::IsAudioChannelOpened() const {
    return channel_open_ && !error_occurred_ && !IsTimeout();
}

bool SerialProtocol::IsLinkAlive() const {
    auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - last_incoming_time_);
    return idle.count() < 20000;
}

void SerialProtocol::CloseAudioChannel(bool send_goodbye) {
    (void)send_goodbye;  // the relay closes the websocket when it sees the close frame
    if (channel_open_) {
        WriteFrame(kTypeClose, nullptr, 0);
    }
    channel_open_ = false;
    // Local close must re-arm the link hello: otherwise ReadLoop keeps quiet (it only
    // replays while !link_ack_) and the board waits for a relay-side close echo that may
    // never come, leaving push notifications undeliverable until the next wake word
    // (review M-4).
    link_ack_ = false;
    last_hello_ = std::chrono::steady_clock::now();
}

bool SerialProtocol::OpenAudioChannel() {
    error_occurred_ = false;
    channel_open_ = false;
    link_ack_ = false;
    // A stale session id must not leak into the new session's first messages (m-2).
    session_id_.clear();
    open_in_progress_ = true;
    struct OpeningGuard {
        std::atomic<bool>& flag;
        ~OpeningGuard() { flag = false; }
    } guard{open_in_progress_};
    last_incoming_time_ = std::chrono::steady_clock::now();
    xEventGroupClearBits(event_group_handle_,
                         SERIAL_PROTOCOL_LINK_ACK_EVENT | SERIAL_PROTOCOL_SERVER_HELLO_EVENT);

    // Link hello: the relay dials the server only after this frame, and takes the
    // device id and path from it.
    auto link_hello = GetLinkHelloMessage();
    if (!WriteFrame(kTypeHello, link_hello)) {
        ESP_LOGE(TAG, "failed to send the link hello");
        SetError(Lang::Strings::SERVER_NOT_CONNECTED, "USB");
        return false;
    }

    EventBits_t ack_bits =
        xEventGroupWaitBits(event_group_handle_, SERIAL_PROTOCOL_LINK_ACK_EVENT, pdTRUE,
                            pdFALSE, pdMS_TO_TICKS(kHelloAckTimeoutMs));
    if (!(ack_bits & SERIAL_PROTOCOL_LINK_ACK_EVENT)) {
        // A separate bit from the server hello: a late hello can no longer be mistaken
        // for the relay's ack (review m-1).
        ESP_LOGE(TAG, "no answer from the relay within %d ms", kHelloAckTimeoutMs);
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    if (!link_ack_) {
        ESP_LOGE(TAG, "the relay could not reach the server");
        SetError(Lang::Strings::SERVER_NOT_CONNECTED, "relay");
        return false;
    }

    // Protocol hello, exactly what WebsocketProtocol sends once its socket is up.
    awaiting_hello_ = true;
    auto message = GetHelloMessage();
    if (!SendText(message)) {
        awaiting_hello_ = false;
        return false;
    }

    EventBits_t hello_bits =
        xEventGroupWaitBits(event_group_handle_, SERIAL_PROTOCOL_SERVER_HELLO_EVENT, pdTRUE,
                            pdFALSE, pdMS_TO_TICKS(kServerHelloTimeoutMs));
    if (!(hello_bits & SERIAL_PROTOCOL_SERVER_HELLO_EVENT)) {
        ESP_LOGE(TAG, "failed to receive the server hello");
        awaiting_hello_ = false;
        SetError(Lang::Strings::SERVER_TIMEOUT);
        return false;
    }

    channel_open_ = true;
    if (on_audio_channel_opened_ != nullptr) {
        on_audio_channel_opened_();
    }
    return true;
}

void SerialProtocol::ProcessPending() {
    // Frames are written synchronously under write_mutex_; nothing is queued.
}

std::string SerialProtocol::GetLinkHelloMessage() {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "v", 1);
    cJSON_AddStringToObject(root, "path", "/xiaozhi/v1/");
    cJSON_AddStringToObject(root, "device-id", SystemInfo::GetMacAddress().c_str());
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

std::string SerialProtocol::GetHelloMessage() {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 1);
    AddClientCapabilities(root);
    cJSON_AddStringToObject(root, "transport", "serial");
    cJSON* audio_params = cJSON_CreateObject();
    cJSON_AddStringToObject(audio_params, "format", "opus");
    cJSON_AddNumberToObject(audio_params, "sample_rate", 16000);
    cJSON_AddNumberToObject(audio_params, "channels", 1);
    cJSON_AddNumberToObject(audio_params, "frame_duration", OPUS_FRAME_DURATION_MS);
    cJSON_AddItemToObject(root, "audio_params", audio_params);
    auto json_str = cJSON_PrintUnformatted(root);
    std::string message(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return message;
}

void SerialProtocol::ParseServerHello(const cJSON* root) {
    // Deliberately no transport check: the hello relayed by usb_relay.py says
    // "websocket" (it is forwarded verbatim from the server), so copying the WS
    // transport guard would wait forever. Only session_id and audio_params matter here.
    if (!awaiting_hello_.exchange(false)) {
        ESP_LOGW(TAG, "unexpected server hello (no handshake in flight); ignoring");
        return;
    }

    auto session_id = cJSON_GetObjectItem(root, "session_id");
    if (cJSON_IsString(session_id)) {
        session_id_ = session_id->valuestring;
        ESP_LOGI(TAG, "Session ID: %s", session_id_.c_str());
    }

    auto audio_params = cJSON_GetObjectItem(root, "audio_params");
    if (cJSON_IsObject(audio_params)) {
        auto sample_rate = cJSON_GetObjectItem(audio_params, "sample_rate");
        if (cJSON_IsNumber(sample_rate)) {
            server_sample_rate_ = sample_rate->valueint;
        }
        auto frame_duration = cJSON_GetObjectItem(audio_params, "frame_duration");
        if (cJSON_IsNumber(frame_duration)) {
            server_frame_duration_ = frame_duration->valueint;
        }
    }

    xEventGroupSetBits(event_group_handle_, SERIAL_PROTOCOL_SERVER_HELLO_EVENT);
}

bool SerialProtocol::WriteFrame(uint8_t type, const std::string& payload) {
    return WriteFrame(type, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
}

bool SerialProtocol::WriteFrame(uint8_t type, const uint8_t* payload, size_t length) {
    if (length > kMaxFrame) {
        ESP_LOGE(TAG, "frame too large: %u bytes", (unsigned)length);
        return false;
    }

    std::vector<uint8_t> frame;
    frame.reserve(length + 2 + length / 32 + 2);
    frame.push_back(kSlipEnd);
    frame.push_back(type);
    for (size_t i = 0; i < length; ++i) {
        uint8_t byte = payload[i];
        if (byte == kSlipEnd) {
            frame.push_back(kSlipEsc);
            frame.push_back(kSlipEscEnd);
        } else if (byte == kSlipEsc) {
            frame.push_back(kSlipEsc);
            frame.push_back(kSlipEscEsc);
        } else {
            frame.push_back(byte);
        }
    }
    frame.push_back(kSlipEnd);

    std::lock_guard<std::recursive_mutex> lock(write_mutex_);
    size_t written = 0;
    int stalled = 0;
    // Audio frames must never stall the audio task: a dead relay would otherwise block
    // ~10 s per frame while holding write_mutex_ (review M-2). Upstream's WS SendAudio
    // returns immediately when the socket is gone; mimic that (drop after ~150 ms).
    const bool is_audio = (type == kTypeBinary);
    const TickType_t write_timeout = pdMS_TO_TICKS(is_audio ? 50 : 500);
    const int max_stalls = is_audio ? 3 : 20;
    while (written < frame.size()) {
        int n = usb_serial_jtag_write_bytes(frame.data() + written, frame.size() - written,
                                            write_timeout);
        if (n > 0) {
            written += static_cast<size_t>(n);
            stalled = 0;
            continue;
        }
        if (++stalled > max_stalls) {
            if (is_audio) {
                // Throttle: 50 dropped frames (~3 s of audio) between messages.
                if (++audio_drop_count_ % 50 == 1) {
                    ESP_LOGW(TAG, "audio frame dropped (%u so far), link stalled",
                             (unsigned)audio_drop_count_);
                }
            } else {
                ESP_LOGE(TAG, "serial write stalled at %u/%u bytes", (unsigned)written,
                         (unsigned)frame.size());
            }
            return false;
        }
    }
    return true;
}

void SerialProtocol::ResetDecoder() {
    in_frame_ = false;
    escaped_ = false;
    overflow_ = false;
    frame_type_ = 0;
    frame_payload_.clear();
}

void SerialProtocol::ReadLoop() {
    uint8_t buffer[512];
    while (running_) {
        int n = usb_serial_jtag_read_bytes(buffer, sizeof(buffer), pdMS_TO_TICKS(100));
        if (n > 0) {
            Feed(buffer, static_cast<size_t>(n));
        }

        // The relay may start after the board, or restart after a crash: repeat the link
        // hello until something acknowledges it. Suppressed while OpenAudioChannel owns
        // the handshake, or every replay makes the relay dial a second websocket (m-7).
        if (!link_ack_ && !channel_open_ && !open_in_progress_) {
            auto now = std::chrono::steady_clock::now();
            if (now - last_hello_ >= std::chrono::milliseconds(kLinkHelloRetryMs)) {
                last_hello_ = now;
                WriteFrame(kTypeHello, GetLinkHelloMessage());
            }
        }
    }
    read_task_ = nullptr;  // lets the destructor know it may tear the group down
}

void SerialProtocol::Feed(const uint8_t* data, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        uint8_t byte = data[i];

        if (byte == kSlipEnd) {
            if (in_frame_) {
                if (!overflow_ && frame_type_ != 0) {
                    HandleFrame(frame_type_, frame_payload_.data(), frame_payload_.size());
                }
                ResetDecoder();
            }
            in_frame_ = true;
            escaped_ = false;
            overflow_ = false;
            frame_type_ = 0;
            frame_payload_.clear();
            continue;
        }

        if (!in_frame_) {
            // Console output and other noise live outside frames; ignore it.
            continue;
        }

        if (frame_type_ == 0) {
            if (byte == 0) {
                // 0x00 is not a valid frame type; treating the next byte as the type would
                // decode a malformed frame as a real one (review m-4). Drop the frame.
                overflow_ = true;
            } else {
                frame_type_ = byte;
            }
            continue;
        }

        if (escaped_) {
            escaped_ = false;
            if (byte == kSlipEscEnd) {
                byte = kSlipEnd;
            } else if (byte == kSlipEscEsc) {
                byte = kSlipEsc;
            } else {
                continue;  // malformed escape; drop the byte and keep the frame
            }
        } else if (byte == kSlipEsc) {
            escaped_ = true;
            continue;
        }

        if (frame_payload_.size() >= kMaxFrame) {
            if (!overflow_) {
                overflow_ = true;
                ESP_LOGW(TAG, "frame overflow, dropping it");
            }
            continue;
        }
        frame_payload_.push_back(byte);
    }
}

void SerialProtocol::HandleFrame(uint8_t type, const uint8_t* payload, size_t length) {
    last_incoming_time_ = std::chrono::steady_clock::now();

    switch (type) {
        case kTypeText: {
            auto root = cJSON_ParseWithLength(reinterpret_cast<const char*>(payload), length);
            if (root == nullptr) {
                ESP_LOGE(TAG, "bad json frame (%u bytes)", (unsigned)length);
                return;
            }
            auto msg_type = cJSON_GetObjectItem(root, "type");
            if (cJSON_IsString(msg_type) && strcmp(msg_type->valuestring, "hello") == 0) {
                ParseServerHello(root);
            } else if (on_incoming_json_ != nullptr) {
                on_incoming_json_(root);
            } else {
                ESP_LOGW(TAG, "no json handler installed");
            }
            cJSON_Delete(root);
            break;
        }
        case kTypeBinary: {
            if (on_incoming_audio_ == nullptr) {
                break;
            }
            AudioStreamPacket packet;
            packet.sample_rate = server_sample_rate_;
            packet.frame_duration = server_frame_duration_;
            packet.timestamp = 0;
            packet.payload.assign(payload, payload + length);
            on_incoming_audio_(std::make_unique<AudioStreamPacket>(std::move(packet)));
            break;
        }
        case kTypeHelloAck: {
            auto root = cJSON_ParseWithLength(reinterpret_cast<const char*>(payload), length);
            bool ok = false;
            if (root != nullptr) {
                auto ok_item = cJSON_GetObjectItem(root, "ok");
                ok = cJSON_IsNumber(ok_item) && ok_item->valueint == 1;
                if (!ok) {
                    auto err = cJSON_GetObjectItem(root, "err");
                    if (cJSON_IsString(err)) {
                        ESP_LOGE(TAG, "relay refused the link: %s", err->valuestring);
                    }
                }
                cJSON_Delete(root);
            }
            link_ack_ = ok;
            if (ok) {
                xEventGroupSetBits(event_group_handle_, SERIAL_PROTOCOL_LINK_ACK_EVENT);
            } else {
                error_occurred_ = true;
                xEventGroupSetBits(event_group_handle_, SERIAL_PROTOCOL_LINK_ACK_EVENT);
            }
            break;
        }
        case kTypeClose: {
            ESP_LOGW(TAG, "relay closed the link");
            channel_open_ = false;
            // The relay dropped the websocket: announce again so it can redial.
            link_ack_ = false;
            last_hello_ = std::chrono::steady_clock::now();
            if (on_audio_channel_closed_ != nullptr) {
                on_audio_channel_closed_();
            }
            break;
        }
        case kTypePing:
            // Echo, as the relay expects: it never answers a ping itself, and the echo is
            // what tells it the board is still there.
            WriteFrame(kTypePing, nullptr, 0);
            break;
        default:
            ESP_LOGW(TAG, "unknown frame type 0x%02X (%u bytes)", type, (unsigned)length);
            break;
    }
}

#endif  // SOC_USB_SERIAL_JTAG_SUPPORTED
