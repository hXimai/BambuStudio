# Bambu Studio Built-in MCP Server

Bambu Studio includes a native, in-process **Model Context Protocol (MCP)** server (`McpRpcServer`) that exposes live control over the Studio UI, 3D scene, presets, OrcaSlicer calibration, slicing, printing, and connected printers—with zero mouse hijacking, zero window focus stealing, and zero external runtime dependencies.

## Transport & Endpoint

- **Streamable HTTP (Recommended Default)**: `POST http://127.0.0.1:28765/mcp`
- **Health Check**: `GET http://127.0.0.1:28765/health`
- **Windows Named Pipe (Internal JSON-RPC 2.0)**: `\\.\pipe\bambu-studio-mcp` (override via `BAMBU_STUDIO_PIPE`)

> **Note on avoiding tool conflicts**: Because Bambu Studio embeds the Streamable HTTP MCP server natively, configure your MCP client directly against `http://127.0.0.1:28765/mcp` (available via **Preferences → MCP → Copy MCP Config**). Do **not** register the legacy external Node.js stdio bridge at the same time, as registering both will expose duplicate tools.

## Client Configuration

```json
{
  "mcpServers": {
    "bambu-studio": {
      "url": "http://127.0.0.1:28765/mcp"
    }
  }
}
```

Configure auto-start, port, and per-group tool toggles in **Preferences → MCP** (`mcp_config.json` in Bambu Studio's user data directory).

## Built-in Tool Groups (37 Tools)

| Group | Tools | Description |
| --- | --- | --- |
| `studio` | `studio_status`, `studio_tab`, `studio_undo`, `studio_redo`, `studio_assembly_view` | Live Studio state, tab switching, undo/redo, exploded assembly view |
| `project` | `project_new`, `project_open`, `project_save`, `project_export` | Create, open, save, and headless export (`3mf`, `gcode_3mf`, `stl`) |
| `scene` | `scene_list`, `plate_add`, `plate_delete`, `plate_select`, `plate_arrange`, `model_import`, `model_add_primitive`, `model_transform`, `model_action`, `model_variable_layer_height`, `model_boolean`, `model_assemble`, `model_add_text`, `model_paint`, `model_brim_ears`, `model_measure` | Full 3D Prepare toolbar & plate management |
| `preset` | `preset_list`, `preset_select`, `preset_save`, `param_get`, `param_set`, `filament_manage` | Live machine/process/filament presets, parameters, colors, AMS map, bed type |
| `slice` | `plate_slice`, `plate_check`, `plate_print` | Native slicing, pre-print hardware & SD card inspection, native Print Plate dialog (`dialog`/`confirm`/`cancel`) & headless `print`/`send` |
| `calib` | `calib_run`, `calib_apply` | OrcaSlicer calibration prints (flowrate, PA, temp, max_vol_speed, retraction, VFA) + apply & save calibrated filament preset |
| `device` | `device_list`, `device_select`, `device_control` | Printer discovery, selection, full telemetry (nozzle/temps/fans/progress/SD card), and device control |

## Threading & Safety

- All `Plater`, `MainFrame`, `PresetBundle`, `Model`, `PartPlate`, and `DeviceManager` calls are marshaled onto the wxWidgets UI thread via `wxGetApp().CallAfter(...)` with shutdown-safe timeouts.
- HTTP connections run on bounded worker threads with socket read/write timeouts so long-running `plate_slice` / `plate_print` operations never block `/health` or status queries.
- All tools expose MCP `annotations` (`readOnlyHint`, `destructiveHint`, `idempotentHint`) for safe client approval policies.
