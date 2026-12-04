# USB serial transport

A board with `CONFIG_USE_SERIAL_PROTOCOL=y` (moji-esp32s3 in this fork) talks to the
server over its USB Serial/JTAG port instead of Wi-Fi. A small relay on the host
(`tools/usb_relay.py` in `hermes-gadget-movecall-moji`) turns those frames into a
WebSocket connection to `xiaozhi-server`, so the server sees an ordinary device.

```
board ──USB Serial/JTAG── relay (Windows) ──ws://127.0.0.1:8000/xiaozhi/v1/?device-id=…── server
```

## Frames

SLIP-style delimiters (`0xC0`), payload escaping `0xC0 -> 0xDB 0xDC`, `0xDB -> 0xDB 0xDD`:

```
frame = 0xC0 | type | payload | 0xC0
```

| type | name | payload |
|---|---|---|
| 0x01 | text | UTF-8 JSON: the same messages the WebSocket transport carries |
| 0x02 | binary | one raw Opus packet (no length header, same as WebSocket v1) |
| 0x03 | close | empty |
| 0x04 | ping | empty; the board echoes it so the relay can tell the port is alive |
| 0x05 | hello | device → relay: `{"v":1,"path":"/xiaozhi/v1/","device-id":"<mac>"}` |
| 0x06 | hello_ack | relay → device: `{"ok":1}` or `{"ok":0,"err":"…"}` |

Nothing above this layer changes: the device `hello`, `listen`, `tts`, `llm`, `alert`
and MCP messages are byte-for-byte the WebSocket protocol (`docs/websocket.md`).

## Handshake

1. `OpenAudioChannel()` sends `hello`. The relay dials
   `<target><path>?device-id=<id>` and sends `hello_ack` with `{"ok":1}`.
2. The device sends the protocol `hello` JSON; the server answers with its hello
   (session id, audio params). The device waits 30 s for the link ack and 10 s for the
   server hello; either timeout raises a normal server error on the display.
3. Audio flows as `0x02` frames in both directions.

## Notes

- The console may share the port. If ESP-IDF already installed the USB Serial/JTAG
  driver for the console, the protocol reuses it instead of failing to install its own;
  log bytes outside frames are ignored by the relay's decoder.
- No Wi-Fi is brought up: OTA checks and assets download are skipped, the firmware is
  updated over USB. `main/assets/emoji/…` is built into the assets partition, so the
  faces survive a reflash.
- Only targets with `SOC_USB_SERIAL_JTAG_SUPPORTED` compile this transport; the source
  is compiled for every board but defines nothing elsewhere.
