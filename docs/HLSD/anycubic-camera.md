# Anycubic printer camera

The Device tab, the MCP camera snapshot and anything else that shows the printer's camera read it through the LAN bridge (`resources/scripts/anycubic_lan_daemon.py`) at `http://127.0.0.1:18988/camera`.

## The printer's own camera

The printer serves its camera as H.264 in FLV at `http://<printer>:18088/flv`, but only after an MQTT `startCapture`. Two things about it shape the design:

- It can take many seconds to start.
- It serves few viewers at a time. A second connection, or a reconnect while the previous connection is still open, is refused.

`FlvRelay` therefore keeps one connection to the printer and shares it with every viewer.

- **Starting.** The first viewer starts the stream. The relay sends `startCapture` and retries the connection for up to `FLV_START_TIMEOUT` before the viewer gets an error. It repeats `startCapture` every `FLV_KEEPALIVE` seconds while streaming, since the printer otherwise stops the camera.
- **New viewers.** The relay parses the FLV tags. A new viewer receives the stream header and the metadata tag first, then the cached AVC (and AAC) sequence headers and the frames from the last keyframe on (see Rare keyframes). It never starts on a frame that depends on one it did not see.
- **Drops and stalls.** When the printer closes the stream, or sends nothing for `FLV_READ_TIMEOUT`, the relay reconnects, and viewers wait for the first keyframe of the new connection. The relay rewrites timestamps so they keep rising by one frame interval across the gap, and players see one continuous stream rather than a restart they would stall on.
- **Closing.** After the last viewer leaves, the relay keeps the connection for `FLV_IDLE_CLOSE` seconds, so a reconnecting player or a snapshot finds it warm. Then it closes and sends `stopCapture`. The Device tab's own stop request does nothing while the relay runs.
- **A busy camera service.** The printer answers `startCapture` on its video report topic. A failure, such as 11402 when its camera service times out during a print, is camera state rather than a printer error. The relay shows it in its status, raises no printer-error notification, and doubles the keepalive interval up to `FLV_KEEPALIVE_MAX` until the service answers normally again. Codes 11400–11499 on other reports are handled the same way.
- **Rare keyframes.** The printer's camera sends keyframes seldom, so the relay keeps the frames since the last keyframe (up to `FLV_GOP_MAX_BYTES`). A new viewer starts on them at once rather than waiting for the next keyframe, which could take longer than the player's stall limit.
- **Slow viewers.** A viewer more than `FLV_CLIENT_MAX_BYTES` behind is dropped and reconnects. It does not hold the others back.

Connections use a short connect timeout and a separate read timeout. One timeout for both used to end healthy streams at the first pause in the data.

`GET /status/camera` reports whether the stream runs and is connected, its last error, the seconds since the last frame and the keyframe interval. The player shows this reason while it reconnects.

The camera settings also offer **Direct** (`/camera?direct=1`). In this mode each view gets its own connection to the printer, as before the relay existed. It is a fallback for a camera the shared stream does not suit, and then only one view can watch at a time.

Some printers serve an MJPEG camera beside or instead of the native one, such as a Rinkhals camera app, mjpg-streamer or acproxycam. While that MJPEG camera runs, the native camera can answer HTTP 503 or time out. When the native camera fails, the bridge looks for an MJPEG snapshot on ports 8080 and 8000, at most once a minute, and `GET /status/camera` returns the stream as `mjpeg_url`. In Auto mode the player then shows that stream in an `<img>`, since flv.js cannot play MJPEG, and an MCP snapshot reads a frame from it.

## Custom cameras

A custom URL from the Device tab's camera settings (typically MJPEG) is relayed to each viewer separately, with the same timeouts. MJPEG servers handle many clients.

The camera settings (mode and custom URL) are saved per printer, keyed by its preset name in the Device tab's printer list. Monitoring another printer applies its settings and sends them to the bridge. The bridge keeps its own copy by printer address in `camera_settings.json` in the data folder and applies it when it starts, so a bridge started for a printer, from the slicer or from MCP, uses that printer's camera before the Device tab is opened. The player sends the settings again when `/status` shows the bridge holds others. A printer with no saved settings uses Auto.

## The Device tab player

The player in `resources/web/anycubic/workbench.html` uses flv.js for FLV and an `<img>` for MJPEG. Once the user starts it, it reconnects by itself until the user stops it:

- after a player error or the end of the stream;
- when no new frame has been decoded for `CAM_STALL_MS`.

Retries back off from 1 to 10 seconds. The player shows Live only once frames are decoded. It skips ahead when it falls more than `CAM_MAX_LATENCY_S` behind the newest buffered frame.

After `CAM_MAX_RETRIES` failed attempts in a row the player stops and waits for the user to start it again. Each attempt builds and tears down a hardware video decoder, and on some GPU drivers endless attempts made the whole screen flicker.

The player also pauses while the Device tab or the window is hidden, and starts again when it is shown. A hidden notebook page does not change `document.hidden` on every backend, so `PrinterWebView::Show` calls the page's `orcaSetPageVisible`. Pausing closes only the page's player: it sends no `stop_capture`, and the bridge keeps serving `/camera.h264` and `/snapshot.jpg` to the AI tools.

## The bridge process

The camera, the notifications and MCP all depend on the bridge process. The slicer starts it when an Anycubic printer is selected, and a watchdog in `AnycubicLink.cpp` checks every five seconds that it still runs. If the process has ended and no other OrcaMartelo window serves the same printer, the watchdog starts it again.

The bundled Python is started with `-I`, so `PYTHONPATH`, `PYTHONHOME` and the user packages of other Python installations on the machine do not reach it. The MCP stdio command uses `-I` for the same reason. The bridge's output goes to `log/anycubic_bridge.log` in the data folder, and the previous run's log is kept as `anycubic_bridge.prev.log`.
