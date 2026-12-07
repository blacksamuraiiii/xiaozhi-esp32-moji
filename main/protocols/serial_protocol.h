#ifndef SERIAL_PROTOCOL_H
#define SERIAL_PROTOCOL_H

#include "protocol.h"

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#define SERIAL_PROTOCOL_LINK_ACK_EVENT (1 << 0)
#define SERIAL_PROTOCOL_SERVER_HELLO_EVENT (1 << 1)

/**
 * USB Serial/JTAG transport: the same SLIP framing the PC-side relay already speaks.
 *
 *   frame = 0xC0 | type | payload | 0xC0
 *   inside the payload: 0xC0 -> 0xDB 0xDC, 0xDB -> 0xDB 0xDD
 *
 *   0x01 text       UTF-8 JSON, both directions (server messages / device messages)
 *   0x02 binary     one raw Opus packet, both directions
 *   0x03 close      no payload
 *   0x04 ping       no payload
 *   0x05 hello      {"v":1,"path":"/xiaozhi/v1/","device-id":"<mac>"} device -> relay
 *   0x06 hello_ack  {"ok":1} or {"ok":0,"err":"..."} relay -> device
 *
 * Everything above the link layer (hello JSON, tts, listen, llm, MCP) is byte-for-byte
 * the WebSocket protocol, so the relay can forward frames to xiaozhi-server unchanged.
 */
class SerialProtocol : public Protocol {
public:
    SerialProtocol();
    ~SerialProtocol() override;

    bool Start() override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;
    // relay 每 10 s 一帧 ping；20 s 内没有任何入向帧就认为链路掉了（relay/中台没在）。
    bool IsLinkAlive() const override;
    void ProcessPending() override;

private:
    static constexpr uint8_t kTypeText = 0x01;
    static constexpr uint8_t kTypeBinary = 0x02;
    static constexpr uint8_t kTypeClose = 0x03;
    static constexpr uint8_t kTypePing = 0x04;
    static constexpr uint8_t kTypeHello = 0x05;
    static constexpr uint8_t kTypeHelloAck = 0x06;

    static constexpr size_t kMaxFrame = 16 * 1024;
    // 10 s, aligned with the WebSocket transport: ReadLoop re-sends the link hello every
    // 5 s, so waiting longer on the main task only freezes the UI (review M-3).
    static constexpr int kHelloAckTimeoutMs = 10000;
    static constexpr int kServerHelloTimeoutMs = 10000;
    static constexpr int kLinkHelloRetryMs = 5000;

    EventGroupHandle_t event_group_handle_ = nullptr;

    // ESP_LOG lines and SLIP frames share this USB endpoint: every writer must hold
    // this lock, or console bytes splice into frame payloads (2026-12-07 field evidence:
    // log bytes woven through the MCP tools/list JSON; audio frames decoding as noise).
    // Recursive because WriteFrame's own error logs re-enter through the hook below.
    static std::recursive_mutex write_mutex_;

    // ESP_LOG funnel: installed in Start(), so log writes take the same lock as frames.
    static int LogVprintfHook(const char* format, va_list args);

    std::atomic<bool> driver_owned_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> channel_open_{false};
    std::atomic<bool> link_ack_{false};
    // Only accept a server hello inside the window opened by OpenAudioChannel, the way
    // the MQTT transport does: a late or duplicated hello otherwise looks like an ack.
    std::atomic<bool> awaiting_hello_{false};
    // Suppress ReadLoop's 5 s hello replay while OpenAudioChannel owns the handshake,
    // otherwise the relay redials once per replay (review m-7).
    std::atomic<bool> open_in_progress_{false};
    uint32_t audio_drop_count_ = 0;
    std::chrono::steady_clock::time_point last_hello_{};
    TaskHandle_t read_task_ = nullptr;

    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
    std::string GetLinkHelloMessage();
    void ParseServerHello(const cJSON* root);

    bool WriteFrame(uint8_t type, const uint8_t* payload, size_t length);
    bool WriteFrame(uint8_t type, const std::string& payload);

    void ReadLoop();
    void Feed(const uint8_t* data, size_t length);
    void HandleFrame(uint8_t type, const uint8_t* payload, size_t length);
    void ResetDecoder();

    bool in_frame_ = false;
    bool escaped_ = false;
    bool overflow_ = false;
    uint8_t frame_type_ = 0;
    std::vector<uint8_t> frame_payload_;
};

#endif  // SERIAL_PROTOCOL_H
