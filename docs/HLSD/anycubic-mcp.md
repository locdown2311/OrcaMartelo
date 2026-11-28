# Anycubic printer MCP server

AI assistants that speak the Model Context Protocol (MCP) can watch and control two things:

- the Anycubic LAN printers set up in OrcaMartelo, every one at once;
- OrcaMartelo itself: presets, settings, models, slicing and printing a plate.

## Where it runs

The server lives in the Anycubic LAN bridge (`resources/scripts/anycubic_lan_daemon.py`). The slicer starts the bridge with its bundled Python when an Anycubic printer is selected, so the server is available whenever OrcaMartelo is open with that printer. The bridge already holds the printer's live state from MQTT and sends its commands. The printer tools are thin views over that state and over `perform_control()`, the same actions the Device tab sends to `/control`.

- `orcamartelo_mcp.py` holds the protocol: the tool list, argument checks against each tool's schema, and the JSON-RPC answers. It has no printer code. Each tool calls the backend method of the same name, which keeps the protocol testable and lets the stdio transport use it without a printer.
- The bridge serves it at `POST http://127.0.0.1:18988/mcp`. This is Streamable HTTP with JSON answers only, since the server never sends messages of its own. The bridge's usual check refuses requests carrying another site's `Origin`, which protects against DNS rebinding.
- `orcamartelo_mcp_stdio.py` is the stdio transport for clients that launch a command, such as Claude Desktop. It forwards each line to `/mcp` and waits as long as the longest tool can take, slicing a plate and then sending it. While the bridge is down it answers by itself with no backend, so the client keeps the server and each tool call explains how to bring the bridge up.

The MCP button in the Device tab shows the client configuration that `GET /mcp/info` returns, with the paths of the bundled Python and the stdio script on this install.

## Several printers

The slicer starts one bridge, on port 18988, for the printer the Device tab shows. That main bridge reads the slicer's printer list (`list_printers`, every Anycubic printer preset with a print host) at start and every 30 seconds. It runs a satellite bridge for each other printer: the same script, with `ORCAMARTELO_MAIN_BRIDGE` set.

Each printer has a port of its own from 18989, kept by address in `bridge_ports.json` in the data folder, so its URLs do not change with the printer the Device tab shows or between sessions. A satellite listens on its printer's port; the main bridge listens on 18988 and on its printer's port. A satellite is connected to its printer as the main bridge is to its own, so every printer's state and camera are live at once.

- **Tools.** Each printer tool takes an optional `printer`, a name or address from `list_printers`. The main bridge runs a tool for its own printer and forwards any other to that printer's satellite as an MCP call. Slicer tools take no printer.
- **The list.** `list_printers` gives each printer its state, print, progress and temperatures, and its camera: a stream URL for video players (the satellite's `/camera`, in Direct mode when the printer uses it, or the printer's custom camera), a picture URL, and the snapshot tool to call. The picture URL, `/snapshot.jpg` on each bridge, answers a JPEG of the camera taken as `get_camera_snapshot` takes it, so a program that reads pictures but cannot decode FLV/H.264 still sees every camera.
- **The slicer.** Only the main bridge is polled by the slicer. A satellite sends its slicer requests (confirmations, camera pictures, the send dialog) to the main bridge's `POST /slicer/relay`, which runs them as its own. A confirmation names the printer it is for.
- **Lifetime.** The main bridge stops its satellites when it shuts down and drops the satellite of a printer no longer listed. A satellite stops by itself when the main bridge stops answering, as when the main bridge is replaced or has crashed. Each satellite logs to `log/anycubic_bridge_<address>.log`.
- **The Device tab.** `select_printer` changes the printer the Device tab shows, and so the one the tools act on when `printer` is left out, as monitoring it in the Device tab does; it leaves the slicer's printer preset alone. The slicer answers first and replaces the main bridge a moment later, since the bridge being replaced relays the answer. The server keeps no session, so a client keeps working with the new main bridge once it is up. The Device tab sees `/status` report another printer and reloads its printer list, which also hands it the new bridge's token.

## Requests the slicer answers

Some work only the slicer process can do. The bridge hands these requests to the GUI over one channel:

1. `AnycubicMcpBridge` in the GUI holds a long poll on `GET /slicer/wait`, which returns `{id, kind, args}`.
2. The GUI re-arms the poll first, then runs the request on the GUI thread, so a dialog or a running slice does not hold up the next request.
3. It posts `{ok, result | error}` to `POST /slicer/result?id=`.
4. `slicer_call()` in the bridge waits for that answer, with a timeout per kind. A missing or failed answer becomes a tool error the model reads.

The kinds are:

- **`camera_snapshot`:** a JPEG frame of the printer's camera. `get_camera_snapshot` returns it as image content and also saves it under `camera_snapshots/` in the data folder (the newest 30), giving the path, so a client can hand the file to a model that reads images. The slicer passes its data folder to the bridge as `ORCAMARTELO_DATA_DIR`.
  - An MJPEG camera (a custom URL) is read by the bridge directly, without the slicer. Another custom URL that is not HTTP, such as RTSP, is decoded by the slicer from that URL, since `/camera` relays only HTTP.
  - The printer's own camera streams H.264 in FLV, which the bundled Python cannot decode. The slicer takes this picture with the FFmpeg it already links for the camera view. That FFmpeg is built without the FLV demuxer, so the bridge serves the same camera at `/camera.h264` as a raw H.264 (Annex B) stream, rewriting each FLV video tag as it passes. The slicer decodes a frame of it on a worker thread and scales it to at most 1280 px wide.
  - When the shared stream gives no frame, the picture is read from the direct stream (`/camera?direct=1`), and the bridge saves that with the printer's camera settings, so its later pictures go there first. A printer the Device tab plays in Direct mode starts there.
- **`confirm`:** a yes/no dialog in OrcaMartelo.
- **Printers:** `list_printers` and `select_printer`.
- **Slicer tools:** `get_state`, `list_presets`, `select_preset`, `get_settings`, `set_settings`, `load_models`, `arrange`, `clear_plate`, `plate_filaments`, `slice` and `send_plate`.
  - `select_preset` and `set_settings` act as the sidebar and the settings tabs do. Changed settings leave the preset modified and unsaved.
  - `slice` and `send_plate` post the plate's slice event when needed, then poll until the result is ready for printing. `send_plate` then sends the plate through `Plater::send_gcode_legacy()` without its dialog. That is the same upload the send dialog starts, with the same Anycubic header processing and the dialog's options as last chosen (`AnycubicSendOptions::load()`), so a plate sent from MCP prints like one sent by hand.

## Confirmation

An assistant must not spoil a print or move the machine on its own, so tools that do any of the following are confirmed:

- heat (`set_temperature`);
- move (`home_axes`, `move_axis`, `extrude`, `run_gcode`);
- feed filament (`load_filament`, `unload_filament`);
- start or stop a print (`stop_print`, `print_printer_file`; `print_file` and `print_plate` open the send dialog instead, where the user starts the print);
- delete objects (`slicer_clear_plate`);
- connect to another printer (`select_printer`).

The bridge asks first (`confirm_action()`). The slicer shows what will happen, in the user's language, and the action runs only on Yes. An unanswered dialog (two minutes) or an action the slicer does not recognise counts as No.

Moving, homing, extruding, G-code and filament loading are refused outright while a print runs or is paused. Pausing, resuming, fans, lights, speed mode, the ACE dryer and backup setting, and slot records are not confirmed. These tools carry `destructiveHint: false`; the confirmed ones carry `destructiveHint: true`.

## Cost

The printer does not report cost. The bridge records the slicer's estimate for each print it sends, keyed by the file name without its extensions, and keeps it across restarts in a small JSON file in the temp folder.

- An upload from the Plater passes `PrintStatistics` (cost, weight and length) through the print host's extended info.
- A file sent from the Device tab or by the MCP tools is read from the G-code's own `; total filament cost` and `; filament used [g]` lines.

The cost spent so far is the estimate scaled by progress. Prints started from the printer or other software have no cost.

## Filament mapping

A multi-color print needs to know which ACE slot prints each filament. Choosing that by text proved impractical, so the user picks it visually in the Anycubic send dialog, with its spool icons and per-filament slot lists:

- `print_plate` slices the plate when needed, then calls `Plater::send_gcode_legacy()` with an `McpSend`. That opens the same send dialog as the Print button and raises OrcaMartelo. The upload, the Anycubic header processing and the options are those of a print sent by hand. Cancelling the dialog is reported to the assistant.
- `print_file` reads the file's filaments from its config lines. The slicer opens the dialog for them (`choose_mapping`) and returns the dialog's extended info. The bridge then uploads the file with that `ams_mapping` and those options.

The dialog matches materials and nearest colors by itself. An assistant may still propose a `mapping`, which is checked against the dialog's rules (a loaded slot of the filament's material; the external spool only for a single filament) and preselected with `preselect_slots()`. The user can change it. `get_print_filaments` lists the filaments, the loaded slots and a suggestion, for the assistant to talk about.
