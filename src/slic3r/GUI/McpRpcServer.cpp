#include "McpRpcServer.hpp"

#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Monitor.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "SelectMachine.hpp"
#include "GLToolbar.hpp"
#include "GLCanvas3D.hpp"
#include "3DScene.hpp"
#include "Tab.hpp"
#include "DeviceManager.hpp"
#include "DeviceCore/DevManager.h"
#include "DeviceCore/DevAxis.h"
#include "DeviceCore/DevBed.h"
#include "DeviceCore/DevCamera.h"
#include "DeviceCore/DevChamber.h"
#include "DeviceCore/DevExtruderSystem.h"
#include "DeviceCore/DevFan.h"
#include "DeviceCore/DevLamp.h"
#include "DeviceCore/DevNozzleSystem.h"
#include "DeviceCore/DevStatus.h"
#include "DeviceCore/DevStorage.h"
#include "Jobs/ProgressIndicator.hpp"
#include "Jobs/PrintJob.hpp"
#include "Jobs/SendJob.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/BrimEarsPoint.hpp"
#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/Calib.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Emboss.hpp"
#include "libslic3r/Format/STL.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include "libslic3r/MeshBoolean.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "nlohmann/json.hpp"

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <future>
#include <memory>
#include <sstream>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace Slic3r {
namespace GUI {

using json = nlohmann::json;

namespace {

constexpr const char *kDefaultPipeName = "\\\\.\\pipe\\bambu-studio-mcp";

class RpcProgressIndicator : public ProgressIndicator {
public:
    std::mutex  mutex;
    int         range{100};
    int         progress{0};
    std::string status;
    std::string error_msg;
    int         error_code{0};

    void clear_percent() override {}
    void show_error_info(wxString msg, int code, wxString desc, wxString) override {
        std::lock_guard<std::mutex> lk(mutex);
        error_code = code;
        error_msg  = msg.utf8_string();
        if (!desc.empty()) error_msg += " (" + desc.utf8_string() + ")";
    }
    void set_range(int r) override { range = r; }
    void set_cancel_callback(CancelFn) override {}
    void set_progress(int pr) override { progress = pr; }
    void set_status_text(const char *t) override {
        std::lock_guard<std::mutex> lk(mutex);
        status = t ? t : "";
    }
    int get_range() const override { return range; }
};

std::shared_ptr<PlaterJob> g_active_job;
std::atomic<bool>          g_headless_rpc_active{false};

struct ScopedHeadlessRpc {
    bool prev;
    explicit ScopedHeadlessRpc(bool enable = true) : prev(g_headless_rpc_active.exchange(enable)) {}
    ~ScopedHeadlessRpc() { g_headless_rpc_active.store(prev); }
};

std::string to_lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string format_duration(double seconds)
{
    long long s = static_cast<long long>(std::llround(std::max(0.0, seconds)));
    long long h = s / 3600;
    long long m = (s % 3600) / 60;
    long long r = s % 60;
    std::ostringstream oss;
    if (h > 0) oss << h << "h";
    if (h > 0 || m > 0) oss << m << "m";
    oss << r << "s";
    return oss.str();
}

std::string json_value_to_config_string(const json &val)
{
    if (val.is_string()) return val.get<std::string>();
    if (val.is_boolean()) return val.get<bool>() ? "1" : "0";
    if (val.is_number_integer()) return std::to_string(val.get<long long>());
    if (val.is_number_float()) {
        std::ostringstream oss;
        oss << val.get<double>();
        return oss.str();
    }
    return val.dump();
}

template<typename Fn>
json run_on_gui_thread(Fn &&fn, int timeout_ms = 60000)
{
    if (!McpRpcServer::instance().is_running()) {
        return json{{"__rpc_error__", {{"code", -32001}, {"message", "Bambu Studio MCP server is shutting down."}}}};
    }

    auto promise = std::make_shared<std::promise<json>>();
    auto future  = promise->get_future();

    wxGetApp().CallAfter([promise, f = std::forward<Fn>(fn)]() mutable {
        ScopedHeadlessRpc headless_guard(true);
        try {
            promise->set_value(f());
        } catch (const std::exception &ex) {
            promise->set_value(json{{"__rpc_error__", {{"code", -32000}, {"message", ex.what()}}}});
        } catch (...) {
            promise->set_value(json{{"__rpc_error__", {{"code", -32000}, {"message", "Unknown C++ exception in Studio GUI thread"}}}});
        }
    });

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1000, timeout_ms));
    while (future.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (!McpRpcServer::instance().is_running()) {
            return json{{"__rpc_error__", {{"code", -32001}, {"message", "Bambu Studio MCP server stopped while waiting for GUI thread."}}}};
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return json{{"__rpc_error__", {{"code", -32002}, {"message", "Timed out waiting for Bambu Studio GUI thread."}}}};
        }
    }
    return future.get();
}

Plater *require_plater()
{
    Plater *plater = wxGetApp().plater();
    if (!plater) throw std::runtime_error("Bambu Studio Plater is not initialized yet.");
    return plater;
}

MainFrame *require_mainframe()
{
    MainFrame *mf = wxGetApp().mainframe;
    if (!mf) throw std::runtime_error("Bambu Studio MainFrame is not initialized yet.");
    return mf;
}

DeviceManager *require_device_manager()
{
    DeviceManager *dm = wxGetApp().getDeviceManager();
    if (!dm) throw std::runtime_error("Bambu Studio DeviceManager is not initialized yet.");
    return dm;
}

json make_error(const json &id, int code, const std::string &message)
{
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

json make_result(const json &id, const json &result)
{
    if (result.is_object() && result.contains("__rpc_error__")) {
        const auto &err = result["__rpc_error__"];
        return make_error(id, err.value("code", -32000), err.value("message", "Studio error"));
    }
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}

std::string active_tab_name()
{
    MainFrame *mf = wxGetApp().mainframe;
    Plater    *pl = wxGetApp().plater();
    if (!mf || !pl) return "unknown";
    if (pl->is_preview_shown()) return "preview";
    if (pl->is_view3D_shown()) return "prepare";
    return "other";
}

std::string job_state_name(std::optional<DevJobState> st)
{
    if (!st.has_value()) return "unknown";
    switch (*st) {
        case JobStateIdle:      return "idle";
        case JobStateSlicing:   return "slicing";
        case JobStatePrepare:   return "prepare";
        case JobStateStarting:  return "starting";
        case JobStateRunning:   return "running";
        case JobStatePause:     return "paused";
        case JobStatePausing:   return "pausing";
        case JobStateResuming:  return "resuming";
        case JobStateFinish:    return "finish";
        case JobStateFailed:    return "failed";
        case JobStateFinishing: return "finishing";
        case JobStateStoppping: return "stopping";
        default:                return "unknown";
    }
}

bool is_studio_liveview_active()
{
    MainFrame *mf = wxGetApp().mainframe;
    if (!mf || !mf->m_monitor) return false;
    StatusPanel *sp = mf->m_monitor->get_status_panel();
    if (!sp) return false;
    MediaPlayCtrl *mpc = sp->get_media_play_ctrl();
    return mpc && mpc->IsLiveviewActive();
}

json enforce_camera_close(MachineObject *dev, bool disable_recording = true, bool disable_timelapse = false, bool turn_off_light = false)
{
    bool liveview_stopped = false;
    if (MainFrame *mf = wxGetApp().mainframe; mf && mf->m_monitor) {
        if (StatusPanel *sp = mf->m_monitor->get_status_panel()) {
            sp->close_camera_fullscreen();
            if (MediaPlayCtrl *mpc = sp->get_media_play_ctrl()) {
                liveview_stopped = mpc->IsLiveviewActive();
                mpc->StopLiveview();
            }
        }
    }

    bool recording_disabled = false;
    bool timelapse_disabled = false;
    bool light_turned_off   = false;
    if (dev) {
        if (disable_recording) {
            dev->command_ipcam_record(false);
            std::vector<int> cams = dev->enable_record_cams;
            for (int cam_id : dev->support_record_cams) {
                if (std::find(cams.begin(), cams.end(), cam_id) == cams.end()) cams.push_back(cam_id);
            }
            for (int cam_id : cams) {
                dev->command_ipcam_record_cam(cam_id, false);
            }
            recording_disabled = true;
        }
        if (disable_timelapse) {
            dev->command_ipcam_timelapse(false);
            timelapse_disabled = true;
        }
        if (turn_off_light && dev->GetLamp()) {
            dev->GetLamp()->CtrlSetChamberLight(DevLamp::LIGHT_EFFECT_OFF);
            light_turned_off = true;
        }
    }

    return json{
        {"cameraClosed", true},
        {"liveviewStopped", liveview_stopped},
        {"recordingDisabled", recording_disabled},
        {"timelapseDisabled", timelapse_disabled},
        {"lightTurnedOff", light_turned_off}
    };
}

json summarize_machine(MachineObject *obj, bool is_selected, bool include_secrets = false)
{
    if (!obj) return json(nullptr);
    std::string state_str = obj->print_status;
    if (state_str.empty() && obj->GetStatus()) {
        state_str = job_state_name(obj->GetStatus()->GetJobState());
    }
    json j{
        {"devId", obj->get_dev_id()},
        {"name", obj->get_dev_name()},
        {"printerModel", obj->get_show_printer_type()},
        {"printerSeries", obj->get_printer_series_str()},
        {"printerTypeId", obj->printer_type},
        {"amsType", obj->get_printer_ams_type()},
        {"ip", obj->get_dev_ip()},
        {"online", obj->is_online()},
        {"selected", is_selected},
        {"connectionType", obj->connection_type()},
        {"lanMode", obj->is_lan_mode_printer()},
        {"cloudMode", obj->is_cloud_mode_printer()},
        {"hasAms", obj->HasAms()},
        {"cameraReady", obj->GetCamera() ? obj->GetCamera()->IsIpcamReady() : false},
        {"cameraRecording", obj->camera_recording_when_printing || !obj->enable_record_cams.empty()},
        {"timelapseEnabled", obj->camera_timelapse},
        {"liveviewActive", is_selected ? is_studio_liveview_active() : false},
        {"lightOn", obj->GetLamp() ? obj->GetLamp()->IsChamberLightOn() : false},
        {"state", state_str},
        {"progress", obj->mc_print_percent},
        {"remainingSeconds", obj->mc_left_time},
        {"remainingMinutes", obj->mc_left_time > 0 ? (obj->mc_left_time / 60) : 0},
        {"layer", obj->curr_layer},
        {"totalLayers", obj->total_layers},
        {"jobName", obj->subtask_name},
        {"gcodeFile", obj->m_gcode_file},
        {"speedPercent", obj->printing_speed_mag},
        {"printError", obj->print_error},
        {"printErrorText", obj->print_error ? obj->get_print_error_str() : ""}
    };
    if (DevBed *bed = obj->GetBed()) {
        j["bedTemp"]       = bed->GetBedTemp();
        j["bedTempTarget"] = bed->GetBedTempTarget();
    }
    if (DevExtderSystem *ext_sys = obj->GetExtderSystem()) {
        json extruders = json::array();
        for (const DevExtder &ext : ext_sys->GetExtruders()) {
            extruders.push_back(json{
                {"id", ext.GetExtId()},
                {"hasNozzle", ext.HasNozzleInstalled()},
                {"nozzleDiameter", ext.GetNozzleDiameter()},
                {"nozzleType", DevNozzle::GetNozzleTypeString(ext.GetNozzleType())},
                {"nozzleFlowType", DevNozzle::GetNozzleFlowTypeString(ext.GetNozzleFlowType())},
                {"nozzleTemp", ext.GetCurrentTemp()},
                {"nozzleTempTarget", ext.GetTargetTemp()},
                {"hasFilament", ext.HasFilamentInExt()}
            });
        }
        j["extruders"] = extruders;
        if (!extruders.empty()) {
            j["nozzleDiameter"]   = extruders[0]["nozzleDiameter"];
            j["nozzleType"]       = extruders[0]["nozzleType"];
            j["nozzleFlowType"]   = extruders[0]["nozzleFlowType"];
            j["nozzleTemp"]       = extruders[0]["nozzleTemp"];
            j["nozzleTempTarget"] = extruders[0]["nozzleTempTarget"];
        }
    }
    if (auto chamber = obj->GetChamber()) {
        j["chamberTemp"]       = chamber->GetChamberTemp();
        j["chamberTempTarget"] = chamber->GetChamberTempTarget();
    }
    if (DevFan *fan = obj->GetFan()) {
        j["fans"] = json{
            {"cooling",   fan->GetCoolingFanSpeed()},
            {"aux",       fan->GetBigFan1Speed()},
            {"chamber",   fan->GetBigFan2Speed()},
            {"heatbreak", fan->GetHeatBreakFanSpeed()}
        };
    }
    if (auto axis = obj->GetAxis()) {
        j["axisHomed"] = json{
            {"x", axis->IsAxisAtHomeX()},
            {"y", axis->IsAxisAtHomeY()},
            {"z", axis->IsAxisAtHomeZ()}
        };
    }
    if (DevStorage *st = obj->GetStorage()) {
        auto sd_state = st->get_sdcard_state();
        std::string sd_str = sd_state == DevStorage::HAS_SDCARD_NORMAL ? "normal"
                           : sd_state == DevStorage::HAS_SDCARD_ABNORMAL ? "abnormal"
                           : sd_state == DevStorage::HAS_SDCARD_READONLY ? "readonly"
                           : "none";
        json sd{{"state", sd_str}};
        int ext_free  = st->get_external_free_kb();
        int ext_total = st->get_external_total_kb();
        if (ext_total > 0 && ext_free >= 0) {
            int used_kb = std::max(0, ext_total - ext_free);
            double pct  = (100.0 * used_kb) / static_cast<double>(ext_total);
            sd["freeKb"]      = ext_free;
            sd["totalKb"]     = ext_total;
            sd["usedKb"]      = used_kb;
            sd["usedPercent"] = std::round(pct * 10.0) / 10.0;
        }
        int int_free  = st->get_internal_free_kb();
        int int_total = st->get_internal_total_kb();
        if (int_total > 0 && int_free >= 0) {
            int used_kb = std::max(0, int_total - int_free);
            double pct  = (100.0 * used_kb) / static_cast<double>(int_total);
            sd["internalFreeKb"]      = int_free;
            sd["internalTotalKb"]     = int_total;
            sd["internalUsedPercent"] = std::round(pct * 10.0) / 10.0;
        }
        j["sdcard"] = sd;
    }
    if (include_secrets) {
        j["accessCode"] = obj->get_access_code();
    }
    return j;
}

json read_slice_summary(Plater *plater, int plate_idx_zero_based)
{
    PartPlateList &plates = plater->get_partplate_list();
    PartPlate     *plate  = plates.get_plate(plate_idx_zero_based);
    if (!plate) {
        return json{{"sliced", false}, {"plateIndex", plate_idx_zero_based + 1}};
    }
    bool valid = plate->is_slice_result_valid();
    GCodeProcessorResult *res = plate->get_slice_result();
    if (!valid || !res) {
        return json{{"sliced", false}, {"plateIndex", plate_idx_zero_based + 1}};
    }
    const auto &mode = res->print_statistics.modes[0];
    double total_vol_mm3 = 0.0;
    double grams = 0.0;
    std::optional<DynamicPrintConfig> full_cfg_opt;
    const ConfigOptionFloats *densities = nullptr;
    if (PresetBundle *pb = wxGetApp().preset_bundle) {
        full_cfg_opt = pb->full_config();
        densities = full_cfg_opt->option<ConfigOptionFloats>("filament_density");
    }
    for (const auto &kv : res->print_statistics.total_volumes_per_extruder) {
        total_vol_mm3 += kv.second;
        double density = 1.24;
        if (densities && !densities->values.empty()) {
            size_t ext_idx = kv.first < densities->values.size() ? kv.first : 0;
            if (densities->values[ext_idx] > 0.1) density = densities->values[ext_idx];
        }
        grams += (kv.second / 1000.0) * density;
    }
    double meters = (total_vol_mm3 / (3.14159265358979 * 0.875 * 0.875)) / 1000.0;

    return json{
        {"sliced", true},
        {"plateIndex", plate_idx_zero_based + 1},
        {"timeSeconds", mode.time},
        {"timeText", format_duration(mode.time)},
        {"filamentVolumeMm3", total_vol_mm3},
        {"filamentGrams", std::round(grams * 100.0) / 100.0},
        {"filamentMeters", std::round(meters * 100.0) / 100.0},
        {"layers", mode.layers_times.size()}
    };
}

void refresh_ui_after_config_change(Plater *plater)
{
    PresetBundle *pb = wxGetApp().preset_bundle;
    if (!pb) return;
    DynamicPrintConfig cfg = pb->full_config();
    if (wxGetApp().mainframe) {
        wxGetApp().mainframe->on_config_changed(&cfg);
    }
    if (plater) {
        plater->on_config_change(cfg);
        plater->update();
    }
}

json dispatch_method(const std::string &method, const json &params, const std::string &pipe_name)
{
    // --- 1. Lifecycle, Navigation & History ---
    if (method == "studio.ping") {
        unsigned long pid = 0;
#ifdef _WIN32
        pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
        pid = static_cast<unsigned long>(getpid());
#endif
        return json{{"ok", true}, {"version", SLIC3R_VERSION}, {"pid", pid}, {"pipe", pipe_name}};
    }

    if (method == "studio.status") {
        return run_on_gui_thread([&]() -> json {
            Plater        *plater = require_plater();
            PresetBundle  *pb     = wxGetApp().preset_bundle;
            PartPlateList &plates = plater->get_partplate_list();
            unsigned long  pid    = 0;
#ifdef _WIN32
            pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
            pid = static_cast<unsigned long>(getpid());
#endif
            json presets = json::object();
            double preset_nozzle = 0.0;
            if (pb) {
                presets["machine"]   = pb->printers.get_selected_preset_name();
                presets["process"]   = pb->prints.get_selected_preset_name();
                presets["filaments"] = pb->filament_presets;
                if (const auto *nd = pb->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")) {
                    if (!nd->values.empty()) {
                        preset_nozzle = nd->values[0];
                        presets["nozzleDiameter"] = preset_nozzle;
                    }
                }
            }
            json selected_device = nullptr;
            bool nozzle_mismatch = false;
            if (DeviceManager *dm = wxGetApp().getDeviceManager()) {
                if (MachineObject *dev = dm->get_selected_machine()) {
                    selected_device = summarize_machine(dev, true, false);
                    if (selected_device.contains("nozzleDiameter") && preset_nozzle > 0.0) {
                        double hw_nozzle = selected_device["nozzleDiameter"].get<double>();
                        if (hw_nozzle > 0.0 && std::fabs(hw_nozzle - preset_nozzle) > 0.01) {
                            nozzle_mismatch = true;
                        }
                    }
                }
            }
            return json{
                {"version", SLIC3R_VERSION},
                {"pid", pid},
                {"projectPath", plater->get_3mf_filename()},
                {"activeTab", active_tab_name()},
                {"plateCount", plates.get_plate_count()},
                {"activePlate", plates.get_curr_plate_index() + 1},
                {"objectCount", plater->model().objects.size()},
                {"slicing", plater->is_background_process_slicing()},
                {"canUndo", plater->can_undo()},
                {"canRedo", plater->can_redo()},
                {"presets", presets},
                {"device", selected_device},
                {"nozzleMismatch", nozzle_mismatch}
            };
        });
    }

    if (method == "studio.set_tab") {
        std::string tab = to_lower(params.value("tab", ""));
        return run_on_gui_thread([tab]() -> json {
            MainFrame *mf = require_mainframe();
            MainFrame::TabPosition pos = MainFrame::tp3DEditor;
            if (tab == "prepare")          pos = MainFrame::tp3DEditor;
            else if (tab == "preview")     pos = MainFrame::tpPreview;
            else if (tab == "device")      pos = MainFrame::tpMonitor;
            else if (tab == "project")     pos = MainFrame::tpProject;
            else if (tab == "calibration") pos = MainFrame::tpCalibration;
            else throw std::runtime_error("Unknown tab: " + tab);
            mf->request_select_tab(pos);
            return json{{"tab", tab}};
        });
    }

    if (method == "studio.undo") {
        return run_on_gui_thread([]() -> json {
            Plater *plater = require_plater();
            if (!plater->can_undo()) return json{{"undone", false}, {"reason", "Nothing to undo"}};
            plater->undo();
            return json{{"undone", true}, {"canUndo", plater->can_undo()}, {"canRedo", plater->can_redo()}};
        });
    }

    if (method == "studio.redo") {
        return run_on_gui_thread([]() -> json {
            Plater *plater = require_plater();
            if (!plater->can_redo()) return json{{"redone", false}, {"reason", "Nothing to redo"}};
            plater->redo();
            return json{{"redone", true}, {"canUndo", plater->can_undo()}, {"canRedo", plater->can_redo()}};
        });
    }

    // --- 2. Project Operations ---
    if (method == "project.new") {
        return run_on_gui_thread([]() -> json {
            Plater *plater = require_plater();
            plater->reset(true);
            return json{{"ok", true}};
        });
    }

    if (method == "project.open") {
        std::string file_path = params.value("path", "");
        if (file_path.empty()) throw std::runtime_error("project.open requires path");
        return run_on_gui_thread([file_path]() -> json {
            Plater *plater = require_plater();
            boost::filesystem::path p(file_path);
            if (to_lower(p.extension().string()) == ".3mf") {
                plater->open_3mf_file(p);
            } else {
                plater->load_files(std::vector<std::string>{file_path});
            }
            return json{
                {"path", file_path},
                {"objectCount", plater->model().objects.size()},
                {"plateCount", plater->get_partplate_list().get_plate_count()}
            };
        });
    }

    if (method == "project.save") {
        std::string file_path = params.value("path", "");
        return run_on_gui_thread([file_path]() -> json {
            Plater *plater = require_plater();
            if (!file_path.empty()) {
                plater->export_3mf(boost::filesystem::path(file_path));
                return json{{"path", file_path}};
            }
            plater->save_project(false);
            return json{{"path", plater->get_3mf_filename()}};
        });
    }

    if (method == "project.export") {
        std::string file_path = params.value("path", "");
        std::string format    = to_lower(params.value("format", "3mf"));
        if (file_path.empty()) throw std::runtime_error("project.export requires path");
        return run_on_gui_thread([file_path, format]() -> json {
            Plater *plater = require_plater();
            if (format == "3mf") {
                plater->export_3mf(boost::filesystem::path(file_path));
            } else if (format == "gcode_3mf") {
                plater->export_3mf(boost::filesystem::path(file_path), SaveStrategy::WithGcode);
            } else if (format == "stl") {
                if (!Slic3r::store_stl(file_path.c_str(), &plater->model(), true)) {
                    throw std::runtime_error("Failed to export STL to: " + file_path);
                }
            } else {
                throw std::runtime_error("Unsupported export format: " + format);
            }
            return json{{"path", file_path}, {"format", format}};
        });
    }

    // --- 3. Plates ---
    if (method == "plate.add") {
        return run_on_gui_thread([]() -> json {
            Plater        *plater = require_plater();
            PartPlateList &plates = plater->get_partplate_list();
            plates.add_plate();
            plater->update();
            return json{{"plateCount", plates.get_plate_count()}, {"activePlate", plates.get_curr_plate_index() + 1}};
        });
    }

    if (method == "plate.delete") {
        int plate_idx = params.contains("plateIndex") ? params["plateIndex"].get<int>() - 1 : -1;
        return run_on_gui_thread([plate_idx]() -> json {
            Plater *plater = require_plater();
            plater->delete_plate(plate_idx);
            PartPlateList &plates = plater->get_partplate_list();
            return json{{"plateCount", plates.get_plate_count()}, {"activePlate", plates.get_curr_plate_index() + 1}};
        });
    }

    if (method == "plate.select") {
        int plate_idx = params.value("plateIndex", 1) - 1;
        return run_on_gui_thread([plate_idx]() -> json {
            Plater *plater = require_plater();
            plater->select_plate(plate_idx, false);
            return json{{"activePlate", plater->get_partplate_list().get_curr_plate_index() + 1}};
        });
    }

    if (method == "plate.arrange") {
        int plate_idx = params.contains("plateIndex") ? params["plateIndex"].get<int>() - 1 : -1;
        return run_on_gui_thread([plate_idx]() -> json {
            Plater *plater = require_plater();
            if (plate_idx >= 0) plater->select_plate(plate_idx, false);
            plater->arrange();
            return json{{"arranged", true}};
        });
    }

    // --- 4. Scene & Model Ops ---
    if (method == "scene.list") {
        int plate_filter = params.contains("plateIndex") ? params["plateIndex"].get<int>() : -1;
        return run_on_gui_thread([plate_filter]() -> json {
            Plater        *plater = require_plater();
            PartPlateList &plates = plater->get_partplate_list();
            Model         &model  = plater->model();

            json plates_json = json::array();
            for (int i = 0; i < plates.get_plate_count(); ++i) {
                PartPlate *plate = plates.get_plate(i);
                plates_json.push_back(json{
                    {"index", i + 1},
                    {"active", i == plates.get_curr_plate_index()},
                    {"sliced", plate ? plate->is_slice_result_valid() : false}
                });
            }

            json objects_json = json::array();
            for (size_t i = 0; i < model.objects.size(); ++i) {
                ModelObject *obj = model.objects[i];
                if (!obj) continue;
                int found_plate = plates.find_instance_belongs(static_cast<int>(i), 0);
                if (found_plate < 0) found_plate = plates.find_instance(static_cast<int>(i), 0);
                int obj_plate = found_plate >= 0 ? (found_plate + 1) : 0;
                if (plate_filter > 0 && obj_plate != plate_filter) continue;

                BoundingBoxf3 bbox = obj->instances.empty() ? obj->raw_bounding_box() : obj->instance_bounding_box(0);
                Vec3d size = bbox.size();
                Vec3d pos(0.0, 0.0, 0.0), rot(0.0, 0.0, 0.0), scl(1.0, 1.0, 1.0);
                if (!obj->instances.empty() && obj->instances[0]) {
                    pos = obj->instances[0]->get_offset();
                    rot = obj->instances[0]->get_rotation() * (180.0 / 3.14159265358979);
                    scl = obj->instances[0]->get_scaling_factor();
                }

                json overrides = json::object();
                for (const std::string &key : obj->config.keys()) {
                    if (const ConfigOption *opt = obj->config.option(key)) overrides[key] = opt->serialize();
                }

                int extruder = 1;
                if (const auto *ext_opt = obj->config.get().option<ConfigOptionInt>("extruder")) {
                    if (ext_opt->value > 0) extruder = ext_opt->value;
                }

                objects_json.push_back(json{
                    {"index", i},
                    {"name", obj->name},
                    {"plateIndex", obj_plate},
                    {"extruder", extruder},
                    {"instanceCount", obj->instances.size()},
                    {"size", {size.x(), size.y(), size.z()}},
                    {"position", {pos.x(), pos.y(), pos.z()}},
                    {"rotation", {rot.x(), rot.y(), rot.z()}},
                    {"scale", {scl.x(), scl.y(), scl.z()}},
                    {"overrides", overrides}
                });
            }

            return json{{"activePlate", plates.get_curr_plate_index() + 1}, {"plates", plates_json}, {"objects", objects_json}};
        });
    }

    if (method == "model.import") {
        std::vector<std::string> paths;
        if (params.contains("paths") && params["paths"].is_array()) {
            for (const auto &p : params["paths"]) paths.push_back(p.get<std::string>());
        }
        if (paths.empty()) throw std::runtime_error("model.import requires non-empty paths");
        int  plate_idx = params.contains("plateIndex") ? params["plateIndex"].get<int>() - 1 : -1;
        bool arrange   = params.value("arrange", false);
        return run_on_gui_thread([paths, plate_idx, arrange]() -> json {
            Plater *plater = require_plater();
            if (plate_idx >= 0) plater->select_plate(plate_idx, false);
            auto loaded = plater->load_files(paths, LoadStrategy::LoadModel, false);
            if (arrange) plater->arrange();
            return json{{"imported", loaded.size()}, {"objectCount", plater->model().objects.size()}};
        });
    }

    if (method == "model.add_primitive") {
        std::string shape = to_lower(params.value("shape", "cube"));
        std::string name  = params.value("name", shape);
        Vec3d       size(20.0, 20.0, 20.0);
        if (params.contains("size") && params["size"].is_array() && params["size"].size() == 3) {
            size = Vec3d(params["size"][0].get<double>(), params["size"][1].get<double>(), params["size"][2].get<double>());
        }
        bool  has_pos = params.contains("position") && params["position"].is_array() && params["position"].size() == 3;
        Vec3d pos(0.0, 0.0, 0.0);
        if (has_pos) {
            pos = Vec3d(params["position"][0].get<double>(), params["position"][1].get<double>(), params["position"][2].get<double>());
        }

        return run_on_gui_thread([shape, name, size, has_pos, pos]() -> json {
            Plater *plater = require_plater();
            TriangleMesh mesh;
            if (shape == "cube" || shape == "box")  mesh = make_cube(size.x(), size.y(), size.z());
            else if (shape == "cylinder")           mesh = make_cylinder(size.x() * 0.5, size.z());
            else if (shape == "sphere")             mesh = make_sphere(size.x() * 0.5);
            else if (shape == "cone")               mesh = make_cone(size.x() * 0.5, size.z());
            else throw std::runtime_error("Unknown primitive shape: " + shape);

            Model         &model = plater->model();
            ModelObject   *obj   = model.add_object(name.c_str(), "", std::move(mesh));
            ModelInstance *inst  = obj->add_instance();
            if (has_pos) {
                inst->set_offset(pos);
            } else {
                Vec3d center = plater->build_volume().bounding_volume().center();
                inst->set_offset(Vec3d(center.x(), center.y(), size.z() * 0.5));
            }
            size_t new_idx = model.objects.size() - 1;
            plater->changed_object(static_cast<int>(new_idx));
            plater->object_list_changed();
            plater->update();
            return json{{"index", new_idx}, {"name", obj->name}};
        });
    }

    if (method == "model.transform") {
        return run_on_gui_thread([params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();

            std::vector<size_t> targets;
            if (!params.contains("target")) throw std::runtime_error("model.transform requires target");
            const auto &t = params["target"];
            if (t.is_number_integer()) {
                long long raw_idx = t.get<long long>();
                if (raw_idx < 0 || static_cast<size_t>(raw_idx) >= model.objects.size())
                    throw std::runtime_error("Object index out of range");
                targets.push_back(static_cast<size_t>(raw_idx));
            } else if (t.is_string()) {
                std::string s = t.get<std::string>();
                if (s == "all") {
                    for (size_t i = 0; i < model.objects.size(); ++i) targets.push_back(i);
                } else {
                    for (size_t i = 0; i < model.objects.size(); ++i) {
                        if (model.objects[i] && model.objects[i]->name == s) targets.push_back(i);
                    }
                }
            }
            if (targets.empty()) throw std::runtime_error("No matching objects found");

            if (params.value("delete", false)) {
                std::sort(targets.rbegin(), targets.rend());
                for (size_t idx : targets) plater->delete_object_from_model(idx, true);
                plater->update();
                return json{{"affected", targets.size()}, {"deleted", true}};
            }

            constexpr double kDeg2Rad = 3.14159265358979 / 180.0;
            for (size_t idx : targets) {
                ModelObject *obj = model.objects[idx];
                if (!obj) continue;
                for (ModelInstance *inst : obj->instances) {
                    if (!inst) continue;
                    if (params.contains("position") && params["position"].is_array() && params["position"].size() == 3) {
                        inst->set_offset(Vec3d(params["position"][0].get<double>(), params["position"][1].get<double>(), params["position"][2].get<double>()));
                    }
                    if (params.contains("translate") && params["translate"].is_array() && params["translate"].size() == 3) {
                        inst->set_offset(inst->get_offset() + Vec3d(params["translate"][0].get<double>(), params["translate"][1].get<double>(), params["translate"][2].get<double>()));
                    }
                    if (params.contains("rotate") && params["rotate"].is_array() && params["rotate"].size() == 3) {
                        inst->set_rotation(Vec3d(
                            params["rotate"][0].get<double>() * kDeg2Rad,
                            params["rotate"][1].get<double>() * kDeg2Rad,
                            params["rotate"][2].get<double>() * kDeg2Rad));
                    }
                    if (params.contains("scale")) {
                        if (params["scale"].is_number()) {
                            double s = params["scale"].get<double>();
                            inst->set_scaling_factor(Vec3d(s, s, s));
                        } else if (params["scale"].is_array() && params["scale"].size() == 3) {
                            inst->set_scaling_factor(Vec3d(params["scale"][0].get<double>(), params["scale"][1].get<double>(), params["scale"][2].get<double>()));
                        }
                    }
                }
                if (params.contains("extruder") && params["extruder"].is_number_integer()) {
                    obj->config.set_key_value("extruder", new ConfigOptionInt(params["extruder"].get<int>()));
                }
                if (params.value("layOnBed", false)) {
                    obj->ensure_on_bed();
                }
                plater->changed_object(static_cast<int>(idx));
            }
            plater->update();
            return json{{"affected", targets.size()}};
        });
    }

    if (method == "model.action") {
        std::string action = to_lower(params.value("action", ""));
        return run_on_gui_thread([action, params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();
            auto ensure_selection = [&]() {
                if (params.contains("objectIndex") && params["objectIndex"].is_number_integer()) {
                    long long raw_idx = params["objectIndex"].get<long long>();
                    if (raw_idx < 0 || static_cast<size_t>(raw_idx) >= model.objects.size())
                        throw std::runtime_error("Valid objectIndex required for model.action");
                    if (GLCanvas3D *canvas = plater->canvas3D()) {
                        canvas->get_selection().add_object(static_cast<unsigned int>(raw_idx), true);
                    }
                } else if (plater->get_selection().is_empty() && !model.objects.empty()) {
                    if (GLCanvas3D *canvas = plater->canvas3D()) {
                        canvas->get_selection().add_object(0u, true);
                    }
                }
            };
            if (action == "orient") {
                ensure_selection();
                plater->orient();
                return json{{"action", "orient"}, {"ok", true}};
            }
            if (action == "clone") {
                ensure_selection();
                plater->clone_selection();
                return json{{"action", "clone"}, {"objectCount", model.objects.size()}};
            }
            if (action == "center") {
                ensure_selection();
                plater->center_selection();
                return json{{"action", "center"}, {"ok", true}};
            }
            if (action == "mirror") {
                ensure_selection();
                std::string axis_s = to_lower(params.value("axis", "x"));
                Axis axis = (axis_s == "y") ? Y : (axis_s == "z" ? Z : X);
                plater->mirror(axis);
                return json{{"action", "mirror"}, {"axis", axis_s}};
            }
            if (action == "split") {
                int idx = params.value("objectIndex", 0);
                ModelObject *obj = (idx >= 0 && static_cast<size_t>(idx) < model.objects.size()) ? model.objects[idx] : nullptr;
                plater->split_object(obj, true);
                return json{{"action", "split"}, {"objectCount", model.objects.size()}};
            }
            if (action == "split_parts") {
                int idx = params.value("objectIndex", 0);
                int vidx = params.value("volumeIndex", 0);
                if (idx < 0 || static_cast<size_t>(idx) >= model.objects.size())
                    throw std::runtime_error("Valid objectIndex required for split_parts");
                ModelObject *obj = model.objects[idx];
                if (!obj || vidx < 0 || static_cast<size_t>(vidx) >= obj->volumes.size())
                    throw std::runtime_error("Valid volumeIndex required for split_parts");
                unsigned int max_ext = static_cast<unsigned int>(std::max<size_t>(1, wxGetApp().preset_bundle->filament_presets.size()));
                size_t parts = obj->volumes[vidx]->split(max_ext);
                plater->changed_object(idx);
                plater->object_list_changed();
                plater->update();
                return json{{"action", "split_parts"}, {"objectIndex", idx}, {"newParts", parts}, {"volumeCount", obj->volumes.size()}};
            }
            if (action == "lay_on_face") {
                int idx = params.value("objectIndex", 0);
                if (idx < 0 || static_cast<size_t>(idx) >= model.objects.size())
                    throw std::runtime_error("Valid objectIndex required for lay_on_face");
                ModelObject *obj = model.objects[idx];
                if (!obj || obj->instances.empty())
                    throw std::runtime_error("Object has no instances");

                auto parse_face_normal = [&](const json &p) -> Vec3d {
                    if (p.contains("normal") && p["normal"].is_array() && p["normal"].size() == 3) {
                        Vec3d n(p["normal"][0].get<double>(), p["normal"][1].get<double>(), p["normal"][2].get<double>());
                        if (n.norm() > 1e-6) return n.normalized();
                    }
                    std::string face = to_lower(p.value("face", "largest"));
                    if (face == "bottom") return Vec3d(0, 0, -1);
                    if (face == "top")    return Vec3d(0, 0,  1);
                    if (face == "front")  return Vec3d(0, -1, 0);
                    if (face == "back")   return Vec3d(0,  1, 0);
                    if (face == "left")   return Vec3d(-1, 0, 0);
                    if (face == "right")  return Vec3d( 1, 0, 0);

                    // "largest": cluster facet normals by quantized direction and pick largest planar area
                    struct Cluster { Vec3d weighted_n{0,0,0}; double area{0.0}; };
                    std::vector<Cluster> clusters;
                    Transform3d inst_mat = obj->instances[0]->get_matrix();
                    for (const ModelVolume *vol : obj->volumes) {
                        if (!vol || !vol->is_model_part()) continue;
                        Transform3d m = inst_mat * vol->get_matrix();
                        const auto &its = vol->mesh().its;
                        for (const auto &tri : its.indices) {
                            Vec3d v0 = m * its.vertices[tri[0]].cast<double>();
                            Vec3d v1 = m * its.vertices[tri[1]].cast<double>();
                            Vec3d v2 = m * its.vertices[tri[2]].cast<double>();
                            Vec3d cr = (v1 - v0).cross(v2 - v0);
                            double a = 0.5 * cr.norm();
                            if (a < 1e-6) continue;
                            Vec3d n = cr.normalized();
                            bool merged = false;
                            for (auto &c : clusters) {
                                if (c.weighted_n.normalized().dot(n) > 0.995) {
                                    c.weighted_n += n * a;
                                    c.area += a;
                                    merged = true;
                                    break;
                                }
                            }
                            if (!merged) clusters.push_back({n * a, a});
                        }
                    }
                    if (clusters.empty()) return Vec3d(0, 0, -1);
                    auto best = std::max_element(clusters.begin(), clusters.end(),
                        [](const Cluster &a, const Cluster &b) { return a.area < b.area; });
                    return best->weighted_n.normalized();
                };

                Vec3d src_n = parse_face_normal(params);
                Vec3d dst_n(0.0, 0.0, -1.0);
                Eigen::Quaterniond q = Eigen::Quaterniond::FromTwoVectors(src_n, dst_n);
                for (ModelInstance *inst : obj->instances) {
                    if (!inst) continue;
                    Transform3d cur = inst->get_transformation().get_matrix_no_offset();
                    Eigen::Matrix3d new_rot = q.toRotationMatrix() * cur.rotation();
                    Vec3d euler = new_rot.eulerAngles(0, 1, 2);
                    inst->set_rotation(euler);
                }
                obj->ensure_on_bed();
                plater->changed_object(idx);
                plater->update();
                return json{{"action", "lay_on_face"}, {"objectIndex", idx}, {"normal", {src_n.x(), src_n.y(), src_n.z()}}};
            }
            if (action == "cut") {
                int    idx = params.value("objectIndex", 0);
                double z   = params.value("z", 10.0);
                if (idx < 0 || static_cast<size_t>(idx) >= model.objects.size())
                    throw std::runtime_error("Valid objectIndex required for cut");
                std::array<Vec3d, 4> plane_pts = {
                    Vec3d(-1000.0, -1000.0, z),
                    Vec3d( 1000.0, -1000.0, z),
                    Vec3d( 1000.0,  1000.0, z),
                    Vec3d(-1000.0,  1000.0, z)
                };
                ModelObjectCutAttributes attrs;
                if (params.value("keepUpper", true)) attrs = attrs | ModelObjectCutAttribute::KeepUpper;
                if (params.value("keepLower", true)) attrs = attrs | ModelObjectCutAttribute::KeepLower;
                plater->cut(static_cast<size_t>(idx), 0, plane_pts, attrs);
                return json{{"action", "cut"}, {"objectIndex", idx}, {"z", z}, {"objectCount", model.objects.size()}};
            }
            throw std::runtime_error("Unknown model.action: " + action);
        });
    }

    // --- 4b. Full 3D Prepare Toolbar Operations ---
    if (method == "model.variable_layer_height") {
        std::string action = to_lower(params.value("action", "adaptive"));
        int         idx    = params.value("objectIndex", 0);
        return run_on_gui_thread([action, idx, params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();
            if (idx < 0 || static_cast<size_t>(idx) >= model.objects.size())
                throw std::runtime_error("Valid objectIndex required");
            ModelObject *obj = model.objects[idx];
            if (!obj) throw std::runtime_error("Object not found");

            auto build_slicing_params = [&]() -> SlicingParameters {
                const DynamicPrintConfig &full_cfg = wxGetApp().preset_bundle->full_config();
                PrintConfig print_cfg;
                print_cfg.apply(full_cfg, true);
                PrintObjectConfig obj_cfg;
                obj_cfg.apply(full_cfg, true);
                obj_cfg.apply(obj->config.get(), true);
                BoundingBoxf3 bb = obj->instances.empty() ? obj->raw_bounding_box() : obj->instance_bounding_box(0);
                double height = std::max(0.2, bb.size().z());
                std::vector<unsigned int> extruders = {0};
                return SlicingParameters::create_from_config(print_cfg, obj_cfg, height, extruders);
            };

            if (action == "get") {
                auto prof = obj->layer_height_profile.get();
                json pts = json::array();
                for (size_t i = 0; i + 1 < prof.size(); i += 2) {
                    pts.push_back(json::array({prof[i], prof[i + 1]}));
                }
                return json{{"objectIndex", idx}, {"hasProfile", !prof.empty()}, {"pointCount", pts.size()}, {"points", pts}};
            }
            if (action == "reset") {
                obj->layer_height_profile.clear();
                plater->changed_object(idx);
                plater->update();
                return json{{"objectIndex", idx}, {"action", "reset"}, {"cleared", true}};
            }
            if (action == "set_profile") {
                if (!params.contains("points") || !params["points"].is_array())
                    throw std::runtime_error("set_profile requires points: [[z, layerHeight], ...]");
                std::vector<coordf_t> prof;
                for (const auto &pt : params["points"]) {
                    if (pt.is_array() && pt.size() >= 2) {
                        prof.push_back(pt[0].get<double>());
                        prof.push_back(pt[1].get<double>());
                    }
                }
                obj->layer_height_profile.set(prof);
                plater->changed_object(idx);
                plater->update();
                return json{{"objectIndex", idx}, {"action", "set_profile"}, {"pointCount", prof.size() / 2}};
            }
            if (action == "adaptive") {
                float quality = params.value("quality", 0.5f);
                unsigned int smooth_radius = params.value("smoothRadius", 5u);
                bool keep_min = params.value("keepMin", false);
                SlicingParameters sp = build_slicing_params();
                std::vector<double> prof = layer_height_profile_adaptive(sp, *obj, quality);
                if (smooth_radius > 0 && !prof.empty()) {
                    prof = smooth_height_profile(prof, sp, HeightProfileSmoothingParams(smooth_radius, keep_min));
                }
                obj->layer_height_profile.set(prof);
                plater->changed_object(idx);
                plater->update();
                return json{
                    {"objectIndex", idx}, {"action", "adaptive"}, {"quality", quality},
                    {"smoothRadius", smooth_radius}, {"pointCount", prof.size() / 2},
                    {"minLayerHeight", sp.min_layer_height}, {"maxLayerHeight", sp.max_layer_height}
                };
            }
            if (action == "smooth") {
                unsigned int radius = params.value("smoothRadius", 5u);
                bool keep_min = params.value("keepMin", false);
                auto prof = obj->layer_height_profile.get();
                if (prof.empty()) throw std::runtime_error("No existing variable layer height profile to smooth. Run adaptive first.");
                SlicingParameters sp = build_slicing_params();
                prof = smooth_height_profile(prof, sp, HeightProfileSmoothingParams(radius, keep_min));
                obj->layer_height_profile.set(prof);
                plater->changed_object(idx);
                plater->update();
                return json{{"objectIndex", idx}, {"action", "smooth"}, {"smoothRadius", radius}, {"pointCount", prof.size() / 2}};
            }
            throw std::runtime_error("Unknown variable_layer_height action: " + action);
        });
    }

    if (method == "model.boolean") {
        std::string op = to_lower(params.value("operation", "union"));
        bool delete_inputs = params.value("deleteInputs", true);
        std::string out_name = params.value("name", "");
        std::vector<size_t> indices;
        if (params.contains("objectIndices") && params["objectIndices"].is_array()) {
            for (const auto &v : params["objectIndices"]) indices.push_back(v.get<size_t>());
        }
        if (indices.size() < 2) throw std::runtime_error("model.boolean requires at least 2 objectIndices");
        return run_on_gui_thread([op, delete_inputs, out_name, indices]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();
            std::string op_code;
            if (op == "union")             op_code = "UNION";
            else if (op == "difference")   op_code = "A_NOT_B";
            else if (op == "intersection") op_code = "INTERSECTION";
            else throw std::runtime_error("Unknown boolean operation: " + op + " (use union, difference, intersection)");

            std::vector<TriangleMesh> world_meshes;
            world_meshes.reserve(indices.size());
            for (size_t idx : indices) {
                if (idx >= model.objects.size() || !model.objects[idx])
                    throw std::runtime_error("Object index out of range: " + std::to_string(idx));
                ModelObject *obj = model.objects[idx];
                Transform3d inst_mat = obj->instances.empty() ? Transform3d::Identity() : obj->instances[0]->get_matrix();
                TriangleMesh combined;
                for (const ModelVolume *vol : obj->volumes) {
                    if (!vol || !vol->is_model_part()) continue;
                    TriangleMesh vm = vol->mesh();
                    vm.transform(inst_mat * vol->get_matrix());
                    combined.merge(vm);
                }
                world_meshes.push_back(std::move(combined));
            }

            std::vector<MeshBoolean::BooleanOperand> operands;
            operands.reserve(world_meshes.size());
            for (const auto &m : world_meshes) {
                operands.push_back({&m});
            }

            std::vector<TriangleMesh> dst_meshes;
            MeshBoolean::make_boolean(operands, dst_meshes, op_code);
            if (dst_meshes.empty())
                throw std::runtime_error("Mesh boolean produced empty geometry (check that operands overlap and are manifold).");

            if (delete_inputs) {
                std::vector<size_t> sorted = indices;
                std::sort(sorted.rbegin(), sorted.rend());
                sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
                for (size_t idx : sorted) plater->delete_object_from_model(idx, true);
            }

            std::string base_name = out_name.empty() ? ("boolean_" + op) : out_name;
            json created = json::array();
            for (size_t i = 0; i < dst_meshes.size(); ++i) {
                if (dst_meshes[i].empty()) continue;
                BoundingBoxf3 bb = dst_meshes[i].bounding_box();
                Vec3d center = bb.center();
                dst_meshes[i].translate(static_cast<float>(-center.x()), static_cast<float>(-center.y()), static_cast<float>(-center.z()));
                std::string n = dst_meshes.size() == 1 ? base_name : (base_name + "_" + std::to_string(i + 1));
                ModelObject *new_obj = model.add_object(n.c_str(), "", std::move(dst_meshes[i]));
                ModelInstance *inst = new_obj->add_instance();
                inst->set_offset(center);
                size_t new_idx = model.objects.size() - 1;
                plater->changed_object(static_cast<int>(new_idx));
                created.push_back(json{{"index", new_idx}, {"name", n}});
            }
            plater->object_list_changed();
            plater->update();
            return json{{"operation", op}, {"created", created}, {"objectCount", model.objects.size()}};
        });
    }

    if (method == "model.assemble") {
        std::string mode = to_lower(params.value("mode", "face_to_face"));
        int src_idx = params.value("sourceIndex", 0);
        int dst_idx = params.value("targetIndex", 1);
        return run_on_gui_thread([mode, src_idx, dst_idx, params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();
            if (src_idx < 0 || static_cast<size_t>(src_idx) >= model.objects.size() ||
                dst_idx < 0 || static_cast<size_t>(dst_idx) >= model.objects.size() || src_idx == dst_idx)
                throw std::runtime_error("Valid distinct sourceIndex and targetIndex required");

            ModelObject *src = model.objects[src_idx];
            ModelObject *dst = model.objects[dst_idx];
            if (!src || !dst || src->instances.empty() || dst->instances.empty())
                throw std::runtime_error("Source or target object has no instance");

            auto face_vec = [](const std::string &f) -> Vec3d {
                std::string lf = to_lower(f);
                if (lf == "top")    return Vec3d(0, 0,  1);
                if (lf == "bottom") return Vec3d(0, 0, -1);
                if (lf == "left")   return Vec3d(-1, 0, 0);
                if (lf == "right")  return Vec3d( 1, 0, 0);
                if (lf == "front")  return Vec3d(0, -1, 0);
                if (lf == "back")   return Vec3d(0,  1, 0);
                return Vec3d(0, 0, -1);
            };

            if (mode == "point_to_point") {
                if (!params.contains("sourcePoint") || !params.contains("targetPoint"))
                    throw std::runtime_error("point_to_point requires sourcePoint and targetPoint [x,y,z]");
                Vec3d sp(params["sourcePoint"][0].get<double>(), params["sourcePoint"][1].get<double>(), params["sourcePoint"][2].get<double>());
                Vec3d tp(params["targetPoint"][0].get<double>(), params["targetPoint"][1].get<double>(), params["targetPoint"][2].get<double>());
                Vec3d delta = tp - sp;
                src->instances[0]->set_offset(src->instances[0]->get_offset() + delta);
                plater->changed_object(src_idx);
                plater->update();
                return json{{"mode", mode}, {"sourceIndex", src_idx}, {"targetIndex", dst_idx}, {"delta", {delta.x(), delta.y(), delta.z()}}};
            }
            if (mode == "center") {
                BoundingBoxf3 sbb = src->instance_bounding_box(0);
                BoundingBoxf3 dbb = dst->instance_bounding_box(0);
                Vec3d delta = dbb.center() - sbb.center();
                if (!params.value("alignX", true)) delta.x() = 0.0;
                if (!params.value("alignY", true)) delta.y() = 0.0;
                if (!params.value("alignZ", false)) delta.z() = 0.0;
                src->instances[0]->set_offset(src->instances[0]->get_offset() + delta);
                plater->changed_object(src_idx);
                plater->update();
                return json{{"mode", mode}, {"sourceIndex", src_idx}, {"targetIndex", dst_idx}, {"delta", {delta.x(), delta.y(), delta.z()}}};
            }
            if (mode == "face_to_face") {
                Vec3d sn = face_vec(params.value("sourceFace", "bottom"));
                Vec3d tn = face_vec(params.value("targetFace", "top"));
                double gap = params.value("gap", 0.0);
                bool center_align = params.value("centerAlign", true);

                // Rotate source so sn aligns with -tn
                Eigen::Quaterniond q = Eigen::Quaterniond::FromTwoVectors(sn, -tn);
                Transform3d cur = src->instances[0]->get_transformation().get_matrix_no_offset();
                Eigen::Matrix3d new_rot = q.toRotationMatrix() * cur.rotation();
                src->instances[0]->set_rotation(new_rot.eulerAngles(0, 1, 2));

                BoundingBoxf3 sbb = src->instance_bounding_box(0);
                BoundingBoxf3 dbb = dst->instance_bounding_box(0);
                Vec3d delta = Vec3d::Zero();
                if (center_align) delta = dbb.center() - sbb.center();
                if (std::abs(tn.z()) > 0.5) {
                    delta.z() = (tn.z() > 0) ? (dbb.max.z() + gap - sbb.min.z()) : (dbb.min.z() - gap - sbb.max.z());
                } else if (std::abs(tn.x()) > 0.5) {
                    delta.x() = (tn.x() > 0) ? (dbb.max.x() + gap - sbb.min.x()) : (dbb.min.x() - gap - sbb.max.x());
                } else if (std::abs(tn.y()) > 0.5) {
                    delta.y() = (tn.y() > 0) ? (dbb.max.y() + gap - sbb.min.y()) : (dbb.min.y() - gap - sbb.max.y());
                }
                src->instances[0]->set_offset(src->instances[0]->get_offset() + delta);
                plater->changed_object(src_idx);
                plater->update();
                return json{{"mode", mode}, {"sourceIndex", src_idx}, {"targetIndex", dst_idx}, {"gap", gap}, {"delta", {delta.x(), delta.y(), delta.z()}}};
            }
            if (mode == "merge") {
                // Merge source object's volumes into target object as sub-parts preserving world pose
                Transform3d dst_inv = dst->instances[0]->get_matrix().inverse();
                Transform3d src_mat = src->instances[0]->get_matrix();
                for (const ModelVolume *sv : src->volumes) {
                    if (!sv) continue;
                    TriangleMesh vm = sv->mesh();
                    vm.transform(dst_inv * src_mat * sv->get_matrix());
                    ModelVolume *nv = dst->add_volume(std::move(vm), sv->type());
                    nv->name = sv->name;
                }
                plater->delete_object_from_model(static_cast<size_t>(src_idx), true);
                int new_dst_idx = (src_idx < dst_idx) ? (dst_idx - 1) : dst_idx;
                plater->changed_object(new_dst_idx);
                plater->object_list_changed();
                plater->update();
                return json{{"mode", "merge"}, {"mergedIntoIndex", new_dst_idx}, {"volumeCount", dst->volumes.size()}, {"objectCount", model.objects.size()}};
            }
            throw std::runtime_error("Unknown model.assemble mode: " + mode);
        });
    }

    if (method == "model.add_text") {
        std::string text = params.value("text", "");
        if (text.empty()) throw std::runtime_error("model.add_text requires non-empty text");
        std::string font_query = to_lower(params.value("font", ""));
        float font_size  = params.value("size", 12.0f);
        float thickness  = params.value("thickness", 2.0f);
        bool  bold       = params.value("bold", false);
        bool  italic     = params.value("italic", false);
        bool  engrave    = params.value("engrave", false);
        double embed     = params.value("embedDepth", 0.0);
        int   obj_idx    = params.contains("objectIndex") ? params["objectIndex"].get<int>() : -1;
        std::string face = to_lower(params.value("face", "top"));

        return run_on_gui_thread([text, font_query, font_size, thickness, bold, italic, engrave, embed, obj_idx, face, params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();

            EmbossStyles fonts = Emboss::get_font_list();
            if (fonts.empty()) throw std::runtime_error("No system TTF fonts found");

            const EmbossStyle *chosen = nullptr;
            if (!font_query.empty()) {
                for (const auto &f : fonts) {
                    if (to_lower(f.name).find(font_query) != std::string::npos) { chosen = &f; break; }
                }
            }
            if (!chosen) {
                for (const auto &f : fonts) {
                    std::string ln = to_lower(f.name);
                    if (ln.find("arial") != std::string::npos || ln.find("segoe") != std::string::npos || ln.find("calibri") != std::string::npos) {
                        chosen = &f;
                        break;
                    }
                }
            }
            if (!chosen) chosen = &fonts.front();

            auto ff_ptr = Emboss::create_font_file(chosen->path.c_str());
            if (!ff_ptr) throw std::runtime_error("Failed to load font file: " + chosen->path);
            Emboss::FontFileWithCache ffc(std::move(ff_ptr));

            FontProp fp(font_size);
            if (bold)   fp.boldness = 0.2f;
            if (italic) fp.skew     = 0.2f;
            double scale = Emboss::get_text_shape_scale(fp, *ffc.font_file);
            EmbossShape emboss_shape;
            HealedExPolygons shapes = Emboss::text2shapes(emboss_shape, ffc, text.c_str(), fp, scale);
            if (shapes.expolygons.empty()) throw std::runtime_error("Text generated empty 2D shape (check font glyph support)");

            auto proj = std::make_unique<Emboss::ProjectScale>(std::make_unique<Emboss::ProjectZ>(thickness / scale), scale);
            indexed_triangle_set its = Emboss::polygons2model(shapes.expolygons, *proj);
            if (its.empty()) throw std::runtime_error("Text generated empty 3D mesh");
            TriangleMesh mesh(std::move(its));

            if (obj_idx >= 0 && static_cast<size_t>(obj_idx) < model.objects.size() && model.objects[obj_idx]) {
                ModelObject *obj = model.objects[obj_idx];
                BoundingBoxf3 obb = obj->instances.empty() ? obj->raw_bounding_box() : obj->instance_bounding_box(0);
                Transform3d inst_inv = obj->instances.empty() ? Transform3d::Identity() : obj->instances[0]->get_matrix().inverse();

                Vec3d surf_pos = obb.center();
                Vec3d surf_n(0, 0, 1);
                if (face == "top")         { surf_pos.z() = obb.max.z(); surf_n = Vec3d(0, 0,  1); }
                else if (face == "bottom") { surf_pos.z() = obb.min.z(); surf_n = Vec3d(0, 0, -1); }
                else if (face == "front")  { surf_pos.y() = obb.min.y(); surf_n = Vec3d(0, -1, 0); }
                else if (face == "back")   { surf_pos.y() = obb.max.y(); surf_n = Vec3d(0,  1, 0); }
                else if (face == "left")   { surf_pos.x() = obb.min.x(); surf_n = Vec3d(-1, 0, 0); }
                else if (face == "right")  { surf_pos.x() = obb.max.x(); surf_n = Vec3d( 1, 0, 0); }

                if (params.contains("position") && params["position"].is_array() && params["position"].size() == 3) {
                    surf_pos = Vec3d(params["position"][0].get<double>(), params["position"][1].get<double>(), params["position"][2].get<double>());
                }
                double offset_along_n = engrave ? (-thickness + 0.05) : (-embed);
                surf_pos += surf_n * offset_along_n;

                Transform3d world_tr = Emboss::create_transformation_onto_surface(surf_pos, surf_n);
                mesh.transform(inst_inv * world_tr);
                ModelVolumeType vtype = engrave ? ModelVolumeType::NEGATIVE_VOLUME : ModelVolumeType::MODEL_PART;
                ModelVolume *vol = obj->add_volume(std::move(mesh), vtype);
                vol->name = "Text_" + text;
                plater->changed_object(obj_idx);
                plater->object_list_changed();
                plater->update();
                return json{
                    {"attachedToObject", obj_idx}, {"volumeIndex", obj->volumes.size() - 1},
                    {"text", text}, {"font", chosen->name}, {"engrave", engrave}, {"face", face}
                };
            } else {
                ModelObject *new_obj = model.add_object(("Text_" + text).c_str(), "", std::move(mesh));
                ModelInstance *inst = new_obj->add_instance();
                if (params.contains("position") && params["position"].is_array() && params["position"].size() == 3) {
                    inst->set_offset(Vec3d(params["position"][0].get<double>(), params["position"][1].get<double>(), params["position"][2].get<double>()));
                } else {
                    Vec3d center = plater->build_volume().bounding_volume().center();
                    inst->set_offset(Vec3d(center.x(), center.y(), thickness * 0.5));
                }
                new_obj->ensure_on_bed();
                size_t new_idx = model.objects.size() - 1;
                plater->changed_object(static_cast<int>(new_idx));
                plater->object_list_changed();
                plater->update();
                return json{{"index", new_idx}, {"name", new_obj->name}, {"text", text}, {"font", chosen->name}};
            }
        });
    }

    if (method == "model.paint") {
        std::string tool   = to_lower(params.value("tool", "color"));
        std::string action = to_lower(params.value("action", ""));
        int         idx    = params.value("objectIndex", 0);
        int         vidx   = params.value("volumeIndex", -1);
        if (action.empty()) throw std::runtime_error("model.paint requires action (clear, height_range, sphere, box, overhang, direction, all)");

        return run_on_gui_thread([tool, action, idx, vidx, params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();
            if (idx < 0 || static_cast<size_t>(idx) >= model.objects.size() || !model.objects[idx])
                throw std::runtime_error("Valid objectIndex required");
            ModelObject *obj = model.objects[idx];

            auto get_annotation = [&](ModelVolume *v) -> FacetsAnnotation & {
                if (tool == "color")      return v->mmu_segmentation_facets;
                if (tool == "support")    return v->supported_facets;
                if (tool == "seam")       return v->seam_facets;
                if (tool == "fuzzy_skin") return v->fuzzy_skin_facets;
                throw std::runtime_error("Unknown paint tool: " + tool + " (use color, support, seam, fuzzy_skin)");
            };

            EnforcerBlockerType target_state = EnforcerBlockerType::ENFORCER;
            if (tool == "color") {
                int ext = params.value("extruder", 1);
                if (ext <= 0) target_state = EnforcerBlockerType::NONE;
                else target_state = static_cast<EnforcerBlockerType>(std::min(ext, static_cast<int>(EnforcerBlockerType::ExtruderMax)));
            } else {
                std::string st = to_lower(params.value("state", "enforcer"));
                if (st == "blocker")     target_state = EnforcerBlockerType::BLOCKER;
                else if (st == "erase" || st == "none") target_state = EnforcerBlockerType::NONE;
                else                     target_state = EnforcerBlockerType::ENFORCER;
            }

            Transform3d inst_mat = obj->instances.empty() ? Transform3d::Identity() : obj->instances[0]->get_matrix();
            size_t total_painted = 0;
            size_t volumes_touched = 0;

            for (size_t vi = 0; vi < obj->volumes.size(); ++vi) {
                if (vidx >= 0 && static_cast<int>(vi) != vidx) continue;
                ModelVolume *vol = obj->volumes[vi];
                if (!vol || !vol->is_model_part()) continue;
                FacetsAnnotation &ann = get_annotation(vol);
                ++volumes_touched;

                if (action == "clear") {
                    ann.reset();
                    continue;
                }

                TriangleSelector sel(vol->mesh());
                if (!ann.empty()) sel.deserialize(ann.get_data(), false);

                Transform3d m = inst_mat * vol->get_matrix();
                const auto &its = vol->mesh().its;

                double z_min = params.value("zMin", -1e9);
                double z_max = params.value("zMax",  1e9);
                double overhang_deg = params.value("overhangAngle", 30.0);
                double cos_overhang = std::cos((90.0 - overhang_deg) * 3.14159265358979 / 180.0);
                double angle_tol = params.value("angleTolerance", 35.0);
                double cos_tol = std::cos(angle_tol * 3.14159265358979 / 180.0);
                Vec3d dir_n(0, 0, 1);
                if (params.contains("normal") && params["normal"].is_array() && params["normal"].size() == 3) {
                    Vec3d n(params["normal"][0].get<double>(), params["normal"][1].get<double>(), params["normal"][2].get<double>());
                    if (n.norm() > 1e-6) dir_n = n.normalized();
                }

                std::vector<Vec3d> centers;
                double radius = params.value("radius", 5.0);
                if (params.contains("center") && params["center"].is_array() && params["center"].size() == 3) {
                    centers.emplace_back(params["center"][0].get<double>(), params["center"][1].get<double>(), params["center"][2].get<double>());
                }
                if (params.contains("points") && params["points"].is_array()) {
                    for (const auto &pt : params["points"]) {
                        if (pt.is_array() && pt.size() >= 3) centers.emplace_back(pt[0].get<double>(), pt[1].get<double>(), pt[2].get<double>());
                    }
                }
                Vec3d bmin(-1e9, -1e9, -1e9), bmax(1e9, 1e9, 1e9);
                if (params.contains("min") && params["min"].is_array() && params["min"].size() == 3)
                    bmin = Vec3d(params["min"][0].get<double>(), params["min"][1].get<double>(), params["min"][2].get<double>());
                if (params.contains("max") && params["max"].is_array() && params["max"].size() == 3)
                    bmax = Vec3d(params["max"][0].get<double>(), params["max"][1].get<double>(), params["max"][2].get<double>());

                for (size_t fi = 0; fi < its.indices.size(); ++fi) {
                    const auto &tri = its.indices[fi];
                    Vec3d v0 = m * its.vertices[tri[0]].cast<double>();
                    Vec3d v1 = m * its.vertices[tri[1]].cast<double>();
                    Vec3d v2 = m * its.vertices[tri[2]].cast<double>();
                    Vec3d c = (v0 + v1 + v2) / 3.0;
                    Vec3d fn = (v1 - v0).cross(v2 - v0);
                    double fn_len = fn.norm();
                    Vec3d wn = (fn_len > 1e-9) ? (fn / fn_len) : Vec3d(0, 0, 1);

                    bool match = false;
                    if (action == "all") {
                        match = true;
                    } else if (action == "height_range") {
                        match = (c.z() >= z_min && c.z() <= z_max);
                    } else if (action == "overhang") {
                        // Downward-facing overhang: wn.z() < -cos_overhang and above bed (> 0.3mm)
                        match = (wn.z() < -cos_overhang && c.z() > 0.3);
                    } else if (action == "direction") {
                        match = (wn.dot(dir_n) >= cos_tol);
                    } else if (action == "sphere") {
                        for (const Vec3d &sc : centers) {
                            if ((c - sc).norm() <= radius) { match = true; break; }
                        }
                    } else if (action == "box") {
                        match = (c.x() >= bmin.x() && c.x() <= bmax.x() &&
                                 c.y() >= bmin.y() && c.y() <= bmax.y() &&
                                 c.z() >= bmin.z() && c.z() <= bmax.z());
                    } else {
                        throw std::runtime_error("Unknown paint action: " + action);
                    }
                    if (match) {
                        sel.set_facet(static_cast<int>(fi), target_state);
                        ++total_painted;
                    }
                }
                ann.set(sel);
            }

            if (tool == "fuzzy_skin" && action != "clear" && target_state == EnforcerBlockerType::ENFORCER) {
                obj->config.set_key_value("fuzzy_skin", new ConfigOptionEnum<FuzzySkinType>(FuzzySkinType::External));
            }
            plater->changed_object(idx);
            plater->update();
            return json{
                {"tool", tool}, {"action", action}, {"objectIndex", idx},
                {"volumesTouched", volumes_touched}, {"facetsPainted", total_painted}
            };
        });
    }

    if (method == "model.brim_ears") {
        std::string action = to_lower(params.value("action", "auto"));
        int         idx    = params.value("objectIndex", 0);
        return run_on_gui_thread([action, idx, params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();
            if (idx < 0 || static_cast<size_t>(idx) >= model.objects.size() || !model.objects[idx])
                throw std::runtime_error("Valid objectIndex required");
            ModelObject *obj = model.objects[idx];
            Transform3d inst_mat = obj->instances.empty() ? Transform3d::Identity() : obj->instances[0]->get_matrix();
            Transform3d inst_inv = inst_mat.inverse();

            if (action == "list") {
                json pts = json::array();
                for (const auto &bp : obj->brim_points) {
                    Vec3d wp = inst_mat * bp.pos.cast<double>();
                    pts.push_back(json{{"position", {wp.x(), wp.y(), wp.z()}}, {"radius", bp.head_front_radius}});
                }
                return json{{"objectIndex", idx}, {"count", pts.size()}, {"points", pts}};
            }
            if (action == "clear") {
                obj->brim_points.clear();
                plater->changed_object(idx);
                plater->update();
                return json{{"objectIndex", idx}, {"action", "clear"}, {"count", 0}};
            }

            float radius = params.value("radius", 5.0f);
            if (action == "add") {
                if (!params.contains("points") || !params["points"].is_array())
                    throw std::runtime_error("brim_ears add requires points: [[x, y], ...]");
                for (const auto &pt : params["points"]) {
                    if (pt.is_array() && pt.size() >= 2) {
                        Vec3d wp(pt[0].get<double>(), pt[1].get<double>(), 0.0);
                        Vec3d op = inst_inv * wp;
                        obj->brim_points.emplace_back(op.cast<float>(), radius, 0);
                    }
                }
            } else if (action == "auto") {
                // Place brim ears on sharp bottom-layer corners (using 2D convex hull vertices of bottom slice)
                BoundingBoxf3 bb = obj->instances.empty() ? obj->raw_bounding_box() : obj->instance_bounding_box(0);
                double z_thresh = bb.min.z() + 0.5;
                Points bottom_pts;
                for (const ModelVolume *vol : obj->volumes) {
                    if (!vol || !vol->is_model_part()) continue;
                    Transform3d m = inst_mat * vol->get_matrix();
                    for (const auto &v : vol->mesh().its.vertices) {
                        Vec3d wp = m * v.cast<double>();
                        if (wp.z() <= z_thresh) bottom_pts.emplace_back(scale_(wp.x()), scale_(wp.y()));
                    }
                }
                Polygon hull = Geometry::convex_hull(bottom_pts);
                double max_angle_deg = params.value("maxAngle", 125.0);
                obj->brim_points.clear();
                size_t n = hull.points.size();
                for (size_t i = 0; i < n; ++i) {
                    Vec2d p_prev = unscale(hull.points[(i + n - 1) % n]);
                    Vec2d p_curr = unscale(hull.points[i]);
                    Vec2d p_next = unscale(hull.points[(i + 1) % n]);
                    Vec2d e1 = (p_prev - p_curr);
                    Vec2d e2 = (p_next - p_curr);
                    if (e1.norm() < 1.0 || e2.norm() < 1.0) continue;
                    double cos_a = std::clamp(e1.normalized().dot(e2.normalized()), -1.0, 1.0);
                    double angle_deg = std::acos(cos_a) * 180.0 / 3.14159265358979;
                    if (angle_deg <= max_angle_deg) {
                        Vec3d op = inst_inv * Vec3d(p_curr.x(), p_curr.y(), bb.min.z());
                        obj->brim_points.emplace_back(op.cast<float>(), radius, 0);
                    }
                }
            } else {
                throw std::runtime_error("Unknown brim_ears action: " + action);
            }

            obj->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(BrimType::btBrimEars));
            plater->changed_object(idx);
            plater->update();
            return json{{"objectIndex", idx}, {"action", action}, {"count", obj->brim_points.size()}, {"radius", radius}};
        });
    }

    if (method == "model.measure") {
        std::string mode = to_lower(params.value("mode", "object"));
        return run_on_gui_thread([mode, params]() -> json {
            Plater *plater = require_plater();
            Model  &model  = plater->model();

            if (mode == "angle") {
                if (!params.contains("vectorA") || !params.contains("vectorB"))
                    throw std::runtime_error("measure angle requires vectorA and vectorB [x,y,z]");
                Vec3d a(params["vectorA"][0].get<double>(), params["vectorA"][1].get<double>(), params["vectorA"][2].get<double>());
                Vec3d b(params["vectorB"][0].get<double>(), params["vectorB"][1].get<double>(), params["vectorB"][2].get<double>());
                double cos_a = std::clamp(a.normalized().dot(b.normalized()), -1.0, 1.0);
                double deg = std::acos(cos_a) * 180.0 / 3.14159265358979;
                return json{{"mode", "angle"}, {"degrees", deg}};
            }
            if (mode == "distance") {
                if (params.contains("pointA") && params.contains("pointB")) {
                    Vec3d a(params["pointA"][0].get<double>(), params["pointA"][1].get<double>(), params["pointA"][2].get<double>());
                    Vec3d b(params["pointB"][0].get<double>(), params["pointB"][1].get<double>(), params["pointB"][2].get<double>());
                    Vec3d d = b - a;
                    return json{{"mode", "distance"}, {"distance", d.norm()}, {"delta", {d.x(), d.y(), d.z()}}};
                }
                int idx_a = params.value("objectA", 0);
                int idx_b = params.value("objectB", 1);
                if (idx_a < 0 || static_cast<size_t>(idx_a) >= model.objects.size() ||
                    idx_b < 0 || static_cast<size_t>(idx_b) >= model.objects.size())
                    throw std::runtime_error("Valid objectA and objectB required");
                BoundingBoxf3 ba = model.objects[idx_a]->instance_bounding_box(0);
                BoundingBoxf3 bb = model.objects[idx_b]->instance_bounding_box(0);
                Vec3d cdelta = bb.center() - ba.center();
                auto axis_gap = [](double a0, double a1, double b0, double b1) {
                    if (a1 < b0) return b0 - a1;
                    if (b1 < a0) return a0 - b1;
                    return 0.0;
                };
                double gx = axis_gap(ba.min.x(), ba.max.x(), bb.min.x(), bb.max.x());
                double gy = axis_gap(ba.min.y(), ba.max.y(), bb.min.y(), bb.max.y());
                double gz = axis_gap(ba.min.z(), ba.max.z(), bb.min.z(), bb.max.z());
                double bbox_gap = std::sqrt(gx * gx + gy * gy + gz * gz);
                return json{
                    {"mode", "distance"}, {"objectA", idx_a}, {"objectB", idx_b},
                    {"centerDistance", cdelta.norm()}, {"centerDelta", {cdelta.x(), cdelta.y(), cdelta.z()}},
                    {"bboxClearance", bbox_gap}, {"bboxGapXYZ", {gx, gy, gz}},
                    {"overlapping", bbox_gap == 0.0}
                };
            }
            // Default: mode == "object"
            int idx = params.value("objectIndex", 0);
            if (idx < 0 || static_cast<size_t>(idx) >= model.objects.size() || !model.objects[idx])
                throw std::runtime_error("Valid objectIndex required");
            ModelObject *obj = model.objects[idx];
            BoundingBoxf3 bb = obj->instances.empty() ? obj->raw_bounding_box() : obj->instance_bounding_box(0);
            Transform3d inst_mat = obj->instances.empty() ? Transform3d::Identity() : obj->instances[0]->get_matrix();
            double area = 0.0;
            double vol_mm3 = 0.0;
            size_t facets = 0;
            for (const ModelVolume *v : obj->volumes) {
                if (!v || !v->is_model_part()) continue;
                Transform3d m = inst_mat * v->get_matrix();
                const auto &its = v->mesh().its;
                facets += its.indices.size();
                for (const auto &tri : its.indices) {
                    Vec3d p0 = m * its.vertices[tri[0]].cast<double>();
                    Vec3d p1 = m * its.vertices[tri[1]].cast<double>();
                    Vec3d p2 = m * its.vertices[tri[2]].cast<double>();
                    area += 0.5 * (p1 - p0).cross(p2 - p0).norm();
                    vol_mm3 += p0.dot(p1.cross(p2)) / 6.0;
                }
            }
            Vec3d sz = bb.size(), ctr = bb.center();
            return json{
                {"mode", "object"}, {"objectIndex", idx}, {"name", obj->name},
                {"min", {bb.min.x(), bb.min.y(), bb.min.z()}},
                {"max", {bb.max.x(), bb.max.y(), bb.max.z()}},
                {"size", {sz.x(), sz.y(), sz.z()}},
                {"center", {ctr.x(), ctr.y(), ctr.z()}},
                {"surfaceAreaMm2", area},
                {"volumeMm3", std::abs(vol_mm3)},
                {"facetCount", facets},
                {"volumeCount", obj->volumes.size()}
            };
        });
    }

    if (method == "studio.assembly_view") {
        bool enabled = params.value("enabled", true);
        bool has_ratio = params.contains("explosionRatio") && params["explosionRatio"].is_number();
        float ratio = has_ratio ? std::clamp(params["explosionRatio"].get<float>(), 1.0f, 3.0f) : 1.0f;
        return run_on_gui_thread([enabled, has_ratio, ratio]() -> json {
            Plater *plater = require_plater();
            if (enabled) {
                plater->select_view_3D("Assemble", true);
                if (has_ratio) {
                    GLVolume::explosion_ratio = ratio;
                    plater->update();
                }
            } else {
                GLVolume::explosion_ratio = 1.0f;
                plater->select_view_3D("3D", true);
            }
            return json{{"assemblyView", enabled}, {"explosionRatio", GLVolume::explosion_ratio}};
        });
    }

    // --- 5. Presets, Parameters & Filaments ---
    if (method == "preset.list") {
        std::string kind   = to_lower(params.value("kind", "process"));
        std::string query  = to_lower(params.value("query", ""));
        bool        compat = params.value("compatibleOnly", true);
        return run_on_gui_thread([kind, query, compat]() -> json {
            PresetBundle *pb = wxGetApp().preset_bundle;
            if (!pb) throw std::runtime_error("PresetBundle not available");
            const PresetCollection *col = nullptr;
            if (kind == "machine")       col = &pb->printers;
            else if (kind == "process")  col = &pb->prints;
            else if (kind == "filament") col = &pb->filaments;
            else throw std::runtime_error("Unknown preset kind: " + kind);

            json items = json::array();
            for (const Preset &preset : *col) {
                if (compat && !preset.is_compatible) continue;
                if (!query.empty() && to_lower(preset.name).find(query) == std::string::npos) continue;
                items.push_back(json{{"name", preset.name}, {"isSystem", preset.is_system}, {"compatible", preset.is_compatible}});
            }
            return json{{"kind", kind}, {"active", col->get_selected_preset_name()}, {"count", items.size()}, {"items", items}};
        });
    }

    if (method == "preset.select") {
        std::string kind = to_lower(params.value("kind", ""));
        std::string name = params.value("name", "");
        size_t      fidx = params.value("filamentIndex", 0);
        if (name.empty()) throw std::runtime_error("preset.select requires name");
        return run_on_gui_thread([kind, name, fidx]() -> json {
            Plater       *plater = require_plater();
            PresetBundle *pb     = wxGetApp().preset_bundle;
            if (!pb) throw std::runtime_error("PresetBundle not available");

            std::string resolved = name;
            if (kind == "machine") {
                if (!pb->printers.select_preset_by_name(name, true))
                    throw std::runtime_error("Machine preset not found: " + name);
                plater->sidebar().update_presets(Preset::TYPE_PRINTER);
            } else if (kind == "process") {
                if (!pb->prints.select_preset_by_name(name, true))
                    throw std::runtime_error("Process preset not found: " + name);
                plater->sidebar().update_presets(Preset::TYPE_PRINT);
            } else if (kind == "filament") {
                if (pb->filaments.find_preset(name, false) == nullptr) {
                    // Fallback: case-insensitive match among compatible filament presets.
                    std::string needle = to_lower(name);
                    std::string matched;
                    for (const Preset &p : pb->filaments) {
                        if (p.is_compatible && to_lower(p.name).find(needle) != std::string::npos) {
                            matched = p.name;
                            break;
                        }
                    }
                    if (matched.empty())
                        throw std::runtime_error("Filament preset not found: " + name + ". Use preset_list(kind='filament') for exact names.");
                    resolved = matched;
                }
                if (fidx >= pb->filament_presets.size()) {
                    plater->on_filament_count_change(fidx + 1);
                }
                pb->set_filament_preset(fidx, resolved);
                if (fidx == 0) {
                    pb->filaments.select_preset_by_name(resolved, true);
                }
                pb->update_multi_material_filament_presets();
                plater->sidebar().update_presets(Preset::TYPE_FILAMENT);
            } else {
                throw std::runtime_error("Unknown preset kind: " + kind);
            }
            wxGetApp().load_current_presets();
            refresh_ui_after_config_change(plater);
            return json{
                {"kind", kind},
                {"selected", resolved},
                {"filamentIndex", fidx},
                {"filaments", pb->filament_presets}
            };
        });
    }

    if (method == "preset.save") {
        std::string kind = to_lower(params.value("kind", "filament"));
        std::string name = params.value("name", "");
        if (name.empty()) throw std::runtime_error("preset.save requires name");
        return run_on_gui_thread([kind, name]() -> json {
            PresetBundle *pb = wxGetApp().preset_bundle;
            if (!pb) throw std::runtime_error("PresetBundle not available");
            if (kind == "machine")       pb->printers.save_current_preset(name, false);
            else if (kind == "process")  pb->prints.save_current_preset(name, false);
            else if (kind == "filament") pb->filaments.save_current_preset(name, false);
            else throw std::runtime_error("Unknown preset kind: " + kind);
            return json{{"saved", true}, {"kind", kind}, {"name", name}};
        });
    }

    if (method == "param.get") {
        std::string scope = to_lower(params.value("scope", "process"));
        std::string query = to_lower(params.value("query", ""));
        bool changed_only = params.value("changedOnly", false);
        int  obj_idx      = params.value("objectIndex", -1);
        std::vector<std::string> keys;
        if (params.contains("keys") && params["keys"].is_array()) {
            for (const auto &k : params["keys"]) keys.push_back(k.get<std::string>());
        }

        return run_on_gui_thread([scope, query, changed_only, obj_idx, keys]() -> json {
            Plater       *plater = require_plater();
            PresetBundle *pb     = wxGetApp().preset_bundle;
            if (!pb) throw std::runtime_error("PresetBundle not available");

            const DynamicPrintConfig *cfg = nullptr;
            std::vector<std::string>  dirty;
            if (scope == "process") {
                cfg   = &pb->prints.get_edited_preset().config;
                dirty = pb->prints.current_dirty_options(true);
            } else if (scope == "filament") {
                cfg   = &pb->filaments.get_edited_preset().config;
                dirty = pb->filaments.current_dirty_options(true);
            } else if (scope == "machine") {
                cfg   = &pb->printers.get_edited_preset().config;
                dirty = pb->printers.current_dirty_options(true);
            } else if (scope == "object") {
                if (obj_idx < 0 || static_cast<size_t>(obj_idx) >= plater->model().objects.size())
                    throw std::runtime_error("Valid objectIndex required for scope=object");
                cfg = &plater->model().objects[obj_idx]->config.get();
            } else {
                throw std::runtime_error("Unknown param scope: " + scope);
            }

            json out = json::object();
            const std::vector<std::string> target_keys =
                !keys.empty() ? keys : (changed_only && scope != "object" ? dirty : cfg->keys());
            for (const std::string &k : target_keys) {
                if (!query.empty() && to_lower(k).find(query) == std::string::npos) continue;
                if (const ConfigOption *opt = cfg->option(k)) out[k] = opt->serialize();
            }
            return json{{"scope", scope}, {"count", out.size()}, {"params", out}};
        });
    }

    if (method == "param.set") {
        std::string scope   = to_lower(params.value("scope", "process"));
        int         obj_idx = params.value("objectIndex", -1);
        if (!params.contains("params") || !params["params"].is_object())
            throw std::runtime_error("param.set requires params object");
        json kv = params["params"];

        return run_on_gui_thread([scope, obj_idx, kv]() -> json {
            Plater       *plater = require_plater();
            PresetBundle *pb     = wxGetApp().preset_bundle;
            if (!pb) throw std::runtime_error("PresetBundle not available");

            std::vector<std::string> updated, unknown;
            if (scope == "object") {
                if (obj_idx < 0 || static_cast<size_t>(obj_idx) >= plater->model().objects.size())
                    throw std::runtime_error("Valid objectIndex required for scope=object");
                ModelObject *obj = plater->model().objects[obj_idx];
                for (auto it = kv.begin(); it != kv.end(); ++it) {
                    const ConfigOptionDef *def = print_config_def.get(it.key());
                    if (!def) { unknown.push_back(it.key()); continue; }
                    std::unique_ptr<ConfigOption> opt(def->create_empty_option());
                    if (opt && opt->deserialize(json_value_to_config_string(it.value()))) {
                        obj->config.set_key_value(it.key(), opt.release());
                        updated.push_back(it.key());
                    } else {
                        unknown.push_back(it.key());
                    }
                }
                plater->changed_object(obj_idx);
                plater->update();
            } else {
                DynamicPrintConfig *cfg = nullptr;
                if (scope == "process")       cfg = &pb->prints.get_edited_preset().config;
                else if (scope == "filament") cfg = &pb->filaments.get_edited_preset().config;
                else if (scope == "machine")  cfg = &pb->printers.get_edited_preset().config;
                else throw std::runtime_error("Unknown param scope: " + scope);

                for (auto it = kv.begin(); it != kv.end(); ++it) {
                    try {
                        cfg->set_deserialize_strict(it.key(), json_value_to_config_string(it.value()));
                        updated.push_back(it.key());
                    } catch (...) {
                        unknown.push_back(it.key());
                    }
                }
                refresh_ui_after_config_change(plater);
            }

            json res{{"scope", scope}, {"updated", updated}};
            if (!unknown.empty()) res["unknown"] = unknown;
            return res;
        });
    }

    if (method == "filament.manage") {
        std::string action = to_lower(params.value("action", ""));
        return run_on_gui_thread([action, params]() -> json {
            Plater       *plater = require_plater();
            PresetBundle *pb     = wxGetApp().preset_bundle;
            if (!pb) throw std::runtime_error("PresetBundle not available");

            if (action == "set_count") {
                size_t count = std::max<size_t>(1, params.value("count", 1));
                plater->on_filament_count_change(count);
                return json{{"action", "set_count"}, {"count", pb->filament_presets.size()}};
            }
            if (action == "set_color") {
                size_t      idx   = params.value("index", 0);
                std::string color = params.value("color", "#FFFFFF");
                auto *opt = pb->project_config.option<ConfigOptionStrings>("filament_colour", true);
                if (opt->values.size() <= idx) opt->values.resize(idx + 1, "#FFFFFF");
                opt->values[idx] = color;
                plater->force_filament_colors_update();
                plater->update();
                return json{{"action", "set_color"}, {"index", idx}, {"color", color}};
            }
            if (action == "set_ams_map") {
                std::vector<int> map_vals;
                if (params.contains("mapping") && params["mapping"].is_array()) {
                    for (const auto &v : params["mapping"]) map_vals.push_back(v.get<int>());
                }
                plater->set_global_filament_map(map_vals);
                return json{{"action", "set_ams_map"}, {"mapping", plater->get_global_filament_map()}};
            }
            if (action == "set_bed_type") {
                std::string bed_name = params.value("bedType", "Textured PEI Plate");
                plater->sidebar().set_bed_type(bed_name);
                return json{{"action", "set_bed_type"}, {"bedType", bed_name}};
            }
            throw std::runtime_error("Unknown filament.manage action: " + action);
        });
    }

    // --- 6. OrcaSlicer Calibration & Filament Tuning ---
    if (method == "calib.run") {
        std::string kind = to_lower(params.value("kind", ""));
        return run_on_gui_thread([kind, params]() -> json {
            Plater *plater = require_plater();
            // Clear existing objects without resetting active machine/process/filament presets.
            if (!plater->model().objects.empty()) {
                plater->delete_all_objects_from_model();
            }
            if (kind == "flowrate") {
                int pass = params.value("pass", 1);
                plater->calib_flowrate(pass);
                return json{{"kind", "flowrate"}, {"pass", pass}, {"objectCount", plater->model().objects.size()}};
            }
            Calib_Params cp;
            cp.extruder_id         = params.value("extruder", 0);
            cp.has_bowden_extruder = params.value("bowden", false);
            cp.print_numbers       = params.value("printNumbers", true);

            if (kind == "pa_line" || kind == "pa_pattern" || kind == "pa_tower") {
                cp.start = params.value("start", 0.0);
                cp.end   = params.value("end", 0.1);
                cp.step  = params.value("step", 0.005);
                cp.mode  = (kind == "pa_line") ? CalibMode::Calib_PA_Line
                         : (kind == "pa_pattern" ? CalibMode::Calib_PA_Pattern : CalibMode::Calib_PA_Tower);
                plater->calib_pa(cp);
            } else if (kind == "temp") {
                cp.start = params.value("start", 230.0);
                cp.end   = params.value("end", 190.0);
                cp.step  = params.value("step", 5.0);
                cp.mode  = CalibMode::Calib_Temp_Tower;
                plater->calib_temp(cp);
            } else if (kind == "max_vol_speed") {
                cp.start = params.value("start", 5.0);
                cp.end   = params.value("end", 25.0);
                cp.step  = params.value("step", 0.5);
                cp.mode  = CalibMode::Calib_Vol_speed_Tower;
                plater->calib_max_vol_speed(cp);
            } else if (kind == "retraction") {
                cp.start = params.value("start", 0.0);
                cp.end   = params.value("end", 2.0);
                cp.step  = params.value("step", 0.1);
                cp.mode  = CalibMode::Calib_Retraction_tower;
                plater->calib_retraction(cp);
            } else if (kind == "vfa") {
                cp.start = params.value("start", 40.0);
                cp.end   = params.value("end", 200.0);
                cp.step  = params.value("step", 10.0);
                cp.mode  = CalibMode::Calib_VFA_Tower;
                plater->calib_VFA(cp);
            } else {
                throw std::runtime_error("Unknown calibration kind: " + kind);
            }
            return json{{"kind", kind}, {"start", cp.start}, {"end", cp.end}, {"step", cp.step}, {"objectCount", plater->model().objects.size()}};
        });
    }

    if (method == "calib.apply") {
        return run_on_gui_thread([params]() -> json {
            Plater       *plater = require_plater();
            PresetBundle *pb     = wxGetApp().preset_bundle;
            if (!pb) throw std::runtime_error("PresetBundle not available");

            DynamicPrintConfig &fcfg = pb->filaments.get_edited_preset().config;
            json patch = json::object();
            double computed_flow = -1.0;

            if (params.contains("flowRatio") && params["flowRatio"].is_number()) {
                double fr = std::round(params["flowRatio"].get<double>() * 10000.0) / 10000.0;
                patch["filament_flow_ratio"] = fr;
            } else if (params.contains("flowModifier") && params["flowModifier"].is_number()) {
                double old_flow = 0.98;
                if (const ConfigOption *opt = fcfg.option("filament_flow_ratio")) {
                    try { old_flow = std::stod(opt->serialize()); } catch (...) {}
                }
                double mod = params["flowModifier"].get<double>();
                computed_flow = std::round((old_flow * (100.0 + mod) / 100.0) * 10000.0) / 10000.0;
                patch["filament_flow_ratio"] = computed_flow;
            }

            if (params.contains("pressureAdvance") && params["pressureAdvance"].is_number()) {
                double pa = std::round(params["pressureAdvance"].get<double>() * 10000.0) / 10000.0;
                patch["enable_pressure_advance"] = "1";
                patch["pressure_advance"] = pa;
            }
            if (params.contains("nozzleTemp") && params["nozzleTemp"].is_number()) {
                patch["nozzle_temperature"] = std::to_string(static_cast<int>(std::llround(params["nozzleTemp"].get<double>())));
            }
            if (params.contains("initialNozzleTemp") && params["initialNozzleTemp"].is_number()) {
                patch["nozzle_temperature_initial_layer"] = std::to_string(static_cast<int>(std::llround(params["initialNozzleTemp"].get<double>())));
            }
            if ((params.contains("bedTemp") && params["bedTemp"].is_number()) ||
                (params.contains("initialBedTemp") && params["initialBedTemp"].is_number())) {
                std::string bed_type = "textured pei plate";
                if (const ConfigOption *opt = pb->prints.get_edited_preset().config.option("curr_bed_type")) {
                    bed_type = to_lower(opt->serialize());
                }
                std::string prefix = "hot_plate_temp";
                if (bed_type.find("textured") != std::string::npos) prefix = "textured_plate_temp";
                else if (bed_type.find("cool") != std::string::npos) prefix = "cool_plate_temp";
                else if (bed_type.find("eng") != std::string::npos) prefix = "eng_plate_temp";
                if (params.contains("bedTemp") && params["bedTemp"].is_number()) {
                    patch[prefix] = std::to_string(static_cast<int>(std::llround(params["bedTemp"].get<double>())));
                }
                if (params.contains("initialBedTemp") && params["initialBedTemp"].is_number()) {
                    patch[prefix + "_initial_layer"] = std::to_string(static_cast<int>(std::llround(params["initialBedTemp"].get<double>())));
                }
            }
            if (params.contains("retractionLength") && params["retractionLength"].is_number()) {
                patch["filament_retraction_length"] = json_value_to_config_string(params["retractionLength"]);
            }
            if (params.contains("maxVolumetricSpeed") && params["maxVolumetricSpeed"].is_number()) {
                patch["filament_max_volumetric_speed"] = json_value_to_config_string(params["maxVolumetricSpeed"]);
            }

            if (patch.empty()) {
                throw std::runtime_error("calib.apply requires at least one measurement (flowModifier, flowRatio, pressureAdvance, nozzleTemp, bedTemp, retractionLength, or maxVolumetricSpeed).");
            }

            std::vector<std::string> updated, unknown;
            for (auto it = patch.begin(); it != patch.end(); ++it) {
                try {
                    fcfg.set_deserialize_strict(it.key(), json_value_to_config_string(it.value()));
                    updated.push_back(it.key());
                } catch (...) {
                    unknown.push_back(it.key());
                }
            }
            refresh_ui_after_config_change(plater);

            json saved = nullptr;
            std::string save_as = params.value("savePresetAs", "");
            if (!save_as.empty()) {
                pb->filaments.save_current_preset(save_as, false);
                saved = json{{"saved", true}, {"kind", "filament"}, {"name", save_as}};
            }

            json res{
                {"applied", {{"scope", "filament"}, {"updated", updated}}},
                {"saved", saved}
            };
            if (!unknown.empty()) res["applied"]["unknown"] = unknown;
            if (computed_flow >= 0.0) res["computedFlow"] = computed_flow;
            return res;
        });
    }

    // --- 7. Slicing & Printing ---
    if (method == "plate.slice") {
        int  plate_idx  = params.contains("plateIndex") ? params["plateIndex"].get<int>() - 1 : -1;
        bool wait       = params.value("wait", true);
        int  timeout_ms = std::clamp(params.value("timeoutMs", 300000), 5000, 600000);

        json started = run_on_gui_thread([plate_idx]() -> json {
            Plater *plater = require_plater();
            int     target = plate_idx >= 0 ? plate_idx : plater->get_partplate_list().get_curr_plate_index();
            if (plate_idx >= 0) plater->select_plate(plate_idx, false);
            plater->reslice();
            return json{{"plateIndex", target}};
        });
        if (started.contains("__rpc_error__")) return started;
        int target_idx = started.value("plateIndex", 0);

        if (!wait) return json{{"sliced", false}, {"slicing", true}, {"plateIndex", target_idx + 1}};

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        while (std::chrono::steady_clock::now() < deadline && McpRpcServer::instance().is_running()) {
            json check = run_on_gui_thread([target_idx]() -> json {
                Plater *plater = require_plater();
                if (plater->is_background_process_slicing()) return json{{"busy", true}};
                json summary = read_slice_summary(plater, target_idx);
                summary["busy"] = false;
                return summary;
            });
            if (check.contains("__rpc_error__")) return check;
            if (!check.value("busy", false)) {
                check.erase("busy");
                return check;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        if (!McpRpcServer::instance().is_running()) {
            throw std::runtime_error("MCP server stopped while waiting for slicing.");
        }
        throw std::runtime_error("Timed out waiting for Studio background slicing to finish.");
    }

    if (method == "plate.check") {
        return run_on_gui_thread([]() -> json {
            Plater        *plater = require_plater();
            PresetBundle  *pb     = wxGetApp().preset_bundle;
            DeviceManager *dm     = require_device_manager();
            MachineObject *dev    = dm->get_selected_machine();

            double preset_nozzle = 0.0;
            if (pb) {
                if (const auto *nd = pb->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")) {
                    if (!nd->values.empty()) preset_nozzle = nd->values[0];
                }
            }

            json warnings = json::array();
            if (!dev) {
                warnings.push_back("No printer selected in Bambu Studio. Call device_select first.");
                return json{{"ready", false}, {"warnings", warnings}};
            }

            json info = summarize_machine(dev, true, false);
            std::string state_str = to_lower(info.value("state", "unknown"));
            bool busy = (state_str == "running" || state_str == "prepare" || state_str == "slicing" ||
                         state_str == "pause" || state_str == "paused" || state_str == "starting");
            if (!info.value("online", false)) warnings.push_back("Printer is offline.");
            if (busy) warnings.push_back("Printer is currently busy (state=" + state_str + ").");

            bool nozzle_mismatch = false;
            if (info.contains("nozzleDiameter") && info["nozzleDiameter"].is_number() && preset_nozzle > 0.0) {
                double hw_nozzle = info["nozzleDiameter"].get<double>();
                if (hw_nozzle > 0.0 && std::fabs(hw_nozzle - preset_nozzle) > 0.01) {
                    nozzle_mismatch = true;
                    warnings.push_back("Nozzle mismatch: Studio preset is " + std::to_string(preset_nozzle) +
                                       "mm, printer hardware has " + std::to_string(hw_nozzle) + "mm.");
                }
            }

            bool sd_cleanup_recommended = false;
            if (info.contains("sdcard") && info["sdcard"].is_object()) {
                const auto &sd = info["sdcard"];
                std::string sd_state = sd.value("state", "unknown");
                if (sd.contains("usedPercent") && sd["usedPercent"].is_number() && sd["usedPercent"].get<double>() >= 70.0) {
                    sd_cleanup_recommended = true;
                    warnings.push_back("SD card usage is >= 70%. Ask the user whether to clean historical SD card files before printing.");
                } else if (sd_state == "abnormal" || sd_state == "readonly") {
                    sd_cleanup_recommended = true;
                    warnings.push_back("SD card state is '" + sd_state + "'. Check or clean the SD card before printing.");
                }
            }

            bool camera_recording_was_on = info.value("cameraRecording", false);
            if (camera_recording_was_on || info.value("liveviewActive", false)) {
                enforce_camera_close(dev, true, false, false);
                if (camera_recording_was_on) {
                    warnings.push_back("Printer continuous SD-card camera recording was enabled and has been automatically disabled to protect the SD card.");
                }
            }

            int active_plate = plater->get_partplate_list().get_curr_plate_index();
            PartPlate *plate = plater->get_partplate_list().get_plate(active_plate);
            bool plate_sliced = plate && plate->is_slice_result_valid();

            return json{
                {"ready", warnings.empty()},
                {"device", info.value("name", info.value("devId", ""))},
                {"printerModel", info.value("printerModel", "")},
                {"online", info.value("online", false)},
                {"state", state_str},
                {"busy", busy},
                {"plateIndex", active_plate + 1},
                {"plateSliced", plate_sliced},
                {"nozzleDiameter", info.value("nozzleDiameter", 0.0)},
                {"presetNozzleDiameter", preset_nozzle},
                {"nozzleMismatch", nozzle_mismatch},
                {"bedTemp", info.value("bedTemp", 0.0)},
                {"nozzleTemp", info.value("nozzleTemp", 0.0)},
                {"cameraRecording", false},
                {"cameraClosed", true},
                {"sdcard", info.contains("sdcard") ? info["sdcard"] : json(nullptr)},
                {"sdCleanupRecommended", sd_cleanup_recommended},
                {"warnings", warnings}
            };
        });
    }

    if (method == "plate.print") {
        int         plate_idx = params.contains("plateIndex") ? params["plateIndex"].get<int>() - 1 : -1;
        std::string action    = to_lower(params.value("action", "dialog"));

        auto parse_opt_str = [&params](const char *key) -> std::string {
            if (!params.contains(key) || params[key].is_null()) return "";
            if (params[key].is_boolean()) return params[key].get<bool>() ? "on" : "off";
            if (params[key].is_string()) return to_lower(params[key].get<std::string>());
            return "";
        };
        auto parse_opt_bool = [&params](const char *key, bool def_val) -> bool {
            if (!params.contains(key) || params[key].is_null()) return def_val;
            if (params[key].is_boolean()) return params[key].get<bool>();
            if (params[key].is_string()) {
                std::string s = to_lower(params[key].get<std::string>());
                return s == "on" || s == "true" || s == "auto" || s == "1";
            }
            return def_val;
        };

        bool        bed_lvl   = parse_opt_bool("bedLeveling", true);
        bool        flow_cali = parse_opt_bool("flowCali", false);
        bool        timelapse = parse_opt_bool("timelapse", false);
        bool        use_ams   = params.value("useAms", true);
        std::string proj_name_override = params.value("projectName", "");

        SelectMachineDialog::RpcPrintDialogOptions dialog_opts;
        dialog_opts.bed_leveling       = parse_opt_str("bedLeveling");
        dialog_opts.flow_cali          = parse_opt_str("flowCali");
        // Strictly default timelapse to "off" to protect printer SD card unless explicitly enabled.
        std::string req_timelapse      = parse_opt_str("timelapse");
        dialog_opts.timelapse          = req_timelapse.empty() ? "off" : req_timelapse;
        dialog_opts.nozzle_offset_cali = parse_opt_str("nozzleOffsetCali");
        dialog_opts.project_name       = proj_name_override;
        dialog_opts.active = !dialog_opts.bed_leveling.empty() || !dialog_opts.flow_cali.empty() ||
                             !dialog_opts.timelapse.empty() || !dialog_opts.nozzle_offset_cali.empty() ||
                             !dialog_opts.project_name.empty();

        auto state_to_json = [](const SelectMachineDialog::RpcPrintDialogState &st) -> json {
            return json{
                {"dialogShown", st.shown},
                {"sendEnabled", st.send_enabled},
                {"sending", st.sending},
                {"plateIndex", st.plate_index},
                {"device", st.printer_name},
                {"devId", st.dev_id},
                {"projectName", st.project_name},
                {"options", {
                    {"bedLeveling", st.bed_leveling},
                    {"flowCali", st.flow_cali},
                    {"timelapse", st.timelapse},
                    {"nozzleOffsetCali", st.nozzle_offset_cali},
                    {"amsMapping", st.ams_mapping}
                }}
            };
        };

        if (action == "dialog") {
            json prep = run_on_gui_thread([plate_idx, dialog_opts, state_to_json]() -> json {
                Plater    *plater = require_plater();
                MainFrame *mf     = require_mainframe();
                int        target = plate_idx >= 0 ? plate_idx : plater->get_partplate_list().get_curr_plate_index();
                PartPlate *plate  = plater->get_partplate_list().get_plate(target);
                if (!plate || !plate->is_slice_result_valid()) {
                    throw std::runtime_error("Plate is not sliced yet. Call plate_slice first.");
                }
                if (plate_idx >= 0) plater->select_plate(plate_idx, false);
                mf->set_print_button_to_default(MainFrame::PrintSelectType::ePrintPlate);
                if (!plater->only_gcode_mode()) plater->apply_background_progress();

                if (auto *dlg = dynamic_cast<SelectMachineDialog *>(plater->get_select_machine_dialog()); dlg && dlg->IsShown()) {
                    if (dialog_opts.active) dlg->apply_rpc_options(dialog_opts);
                    json out = state_to_json(dlg->get_rpc_dialog_state());
                    out["triggered"] = true;
                    out["action"]    = "dialog";
                    out["alreadyOpen"] = true;
                    return out;
                }

                if (dialog_opts.active) {
                    SelectMachineDialog::set_pending_rpc_options(dialog_opts);
                }
                wxGetApp().CallAfter([]() {
                    if (Plater *pl = wxGetApp().plater()) {
                        wxPostEvent(pl, SimpleEvent(EVT_GLTOOLBAR_PRINT_PLATE));
                    }
                });
                return json{{"triggered", true}, {"plateIndex", target + 1}, {"action", "dialog"}, {"opening", true}};
            });
            if (prep.contains("__rpc_error__")) return prep;
            if (!prep.value("opening", false)) return prep;

            // Wait briefly off the GUI thread for SelectMachineDialog to become visible and read back actual options.
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            while (std::chrono::steady_clock::now() < deadline && McpRpcServer::instance().is_running()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                json polled = run_on_gui_thread([state_to_json]() -> json {
                    Plater *plater = require_plater();
                    if (auto *dlg = dynamic_cast<SelectMachineDialog *>(plater->get_select_machine_dialog()); dlg && dlg->IsShown()) {
                        json out = state_to_json(dlg->get_rpc_dialog_state());
                        out["triggered"] = true;
                        out["action"]    = "dialog";
                        return out;
                    }
                    return json{{"waiting", true}};
                });
                if (polled.contains("__rpc_error__")) return polled;
                if (!polled.value("waiting", false)) return polled;
            }
            return prep;
        }

        if (action == "confirm") {
            return run_on_gui_thread([dialog_opts, state_to_json]() -> json {
                Plater *plater = require_plater();
                auto   *dlg    = dynamic_cast<SelectMachineDialog *>(plater->get_select_machine_dialog());
                if (!dlg || !dlg->IsShown()) {
                    throw std::runtime_error("Native Print Plate dialog is not open. Call plate_print(action='dialog') first.");
                }
                if (dialog_opts.active) {
                    dlg->apply_rpc_options(dialog_opts);
                }
                SelectMachineDialog::RpcPrintDialogState st = dlg->get_rpc_dialog_state();
                if (!st.send_enabled) {
                    json out = state_to_json(st);
                    out["triggered"] = false;
                    out["ok"]        = false;
                    out["action"]    = "confirm";
                    out["errorMessage"] = "Send button is currently disabled in the Print Plate dialog (check printer online/idle state and AMS mapping).";
                    return out;
                }
                wxGetApp().CallAfter([dlg]() {
                    if (dlg && dlg->IsShown()) dlg->trigger_rpc_send();
                });
                json out = state_to_json(st);
                out["triggered"] = true;
                out["ok"]        = true;
                out["action"]    = "confirm";
                out["message"]   = "Clicked Send in the native Print Plate dialog; Bambu Studio is uploading and starting the print.";
                return out;
            });
        }

        if (action == "cancel") {
            return run_on_gui_thread([]() -> json {
                Plater *plater = require_plater();
                auto   *dlg    = dynamic_cast<SelectMachineDialog *>(plater->get_select_machine_dialog());
                bool    closed = false;
                if (dlg && dlg->IsShown()) {
                    wxGetApp().CallAfter([dlg]() {
                        if (dlg && dlg->IsShown()) dlg->trigger_rpc_cancel();
                    });
                    closed = true;
                }
                return json{{"triggered", closed}, {"action", "cancel"}, {"closed", closed}};
            });
        }

        std::string ams_map  = "[0]";
        std::string ams_map2 = "[{\"ams_id\":0,\"slot_id\":0}]";
        if (params.contains("amsMapping") && params["amsMapping"].is_array() && !params["amsMapping"].empty()) {
            ams_map = params["amsMapping"].dump();
            json m2 = json::array();
            for (const auto &v : params["amsMapping"]) {
                int slot = v.is_number_integer() ? v.get<int>() : 0;
                if (slot < 0) {
                    m2.push_back(json{{"ams_id", 255}, {"slot_id", 254}});
                } else {
                    m2.push_back(json{{"ams_id", slot / 4}, {"slot_id", slot % 4}});
                }
            }
            ams_map2 = m2.dump();
        }

        // Headless SendJob ("send") or PrintJob ("print"): zero modal dialogs, zero manual clicking.
        auto pri       = std::make_shared<RpcProgressIndicator>();
        auto done_flag = std::make_shared<std::atomic<bool>>(false);

        json init = run_on_gui_thread([=]() -> json {
            Plater        *plater = require_plater();
            DeviceManager *dm     = require_device_manager();
            MachineObject *dev    = dm->get_selected_machine();
            if (!dev) throw std::runtime_error("No printer selected in Bambu Studio. Call device_select first.");

            int        target = plate_idx >= 0 ? plate_idx : plater->get_partplate_list().get_curr_plate_index();
            PartPlate *plate  = plater->get_partplate_list().get_plate(target);
            if (!plate || !plate->is_slice_result_valid()) {
                throw std::runtime_error("Plate is not sliced yet. Call plate_slice first.");
            }
            if (plate_idx >= 0) plater->select_plate(plate_idx, false);

            int export_rc = plater->send_gcode(target);
            if (export_rc < 0) {
                throw std::runtime_error("Failed to package sliced plate into printable 3MF (rc=" + std::to_string(export_rc) + ").");
            }

            std::string proj_name = proj_name_override;
            if (proj_name.empty()) {
                proj_name = plater->get_project_name().utf8_string();
                if (proj_name.empty()) proj_name = "mcp_plate_" + std::to_string(target + 1);
            }
            bool has_sd = dev->GetStorage() && dev->GetStorage()->get_sdcard_state() == DevStorage::SdcardState::HAS_SDCARD_NORMAL;

            if (g_active_job && g_active_job->is_running()) {
                throw std::runtime_error("Another send/print job is already running in Bambu Studio.");
            }

            if (action == "print") {
                auto job = std::make_shared<PrintJob>(pri, plater, dev->get_dev_id());
                job->m_dev_ip                 = dev->get_dev_ip();
                job->m_ftp_folder             = dev->get_ftp_folder();
                job->m_access_code            = dev->get_access_code();
                job->m_local_use_ssl_for_ftp  = dev->local_use_ssl_for_ftp;
                job->m_local_use_ssl_for_mqtt = dev->local_use_ssl_for_mqtt;
                job->connection_type          = dev->connection_type();
                job->cloud_print_only         = dev->is_support_cloud_print_only;
                job->m_print_type             = "from_normal";
                job->set_project_name(proj_name);
                job->task_ams_mapping         = ams_map;
                job->task_ams_mapping2        = ams_map2;
                job->task_nozzles_info        = "[]";
                job->has_sdcard               = has_sd;
                job->could_emmc_print         = dev->is_support_print_with_emmc;
                job->task_use_ams             = use_ams && dev->HasAms();
                job->set_print_config("auto", bed_lvl, flow_cali, false, timelapse, true, false, bed_lvl ? 1 : 0, flow_cali ? 1 : 0, 0, 0);
                job->on_success([done_flag]() { done_flag->store(true); });
                g_active_job = job;
                job->start();
            } else {
                auto job = std::make_shared<SendJob>(pri, plater, dev->get_dev_id());
                job->m_dev_ip                 = dev->get_dev_ip();
                job->m_access_code            = dev->get_access_code();
                job->m_local_use_ssl_for_ftp  = dev->local_use_ssl_for_ftp;
                job->m_local_use_ssl_for_mqtt = dev->local_use_ssl_for_mqtt;
                job->connection_type          = dev->connection_type();
                job->cloud_print_only         = true;
                job->has_sdcard               = has_sd;
                job->set_project_name(proj_name);
                job->on_success([done_flag]() { done_flag->store(true); });
                g_active_job = job;
                job->start();
            }

            return json{{"started", true}, {"plateIndex", target + 1}, {"device", dev->get_dev_name()}, {"projectName", proj_name}};
        });
        if (init.contains("__rpc_error__")) return init;

        // Wait off the GUI thread for job completion (up to 90s).
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        while (std::chrono::steady_clock::now() < deadline && McpRpcServer::instance().is_running()) {
            if (done_flag->load()) break;
            {
                std::lock_guard<std::mutex> lk(pri->mutex);
                if (pri->error_code != 0) break;
            }
            bool running = run_on_gui_thread([]() -> json {
                return json{{"running", g_active_job && g_active_job->is_running()}};
            }).value("running", false);
            if (!running) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        std::lock_guard<std::mutex> lk(pri->mutex);
        return json{
            {"triggered", true},
            {"ok", pri->error_code == 0},
            {"action", action},
            {"plateIndex", init["plateIndex"]},
            {"device", init["device"]},
            {"projectName", init["projectName"]},
            {"progress", pri->progress},
            {"status", pri->status},
            {"errorCode", pri->error_code},
            {"errorMessage", pri->error_msg}
        };
    }

    // --- 8. Device Connection & Camera ---
    if (method == "device.list") {
        return run_on_gui_thread([]() -> json {
            DeviceManager *dm       = require_device_manager();
            MachineObject *selected = dm->get_selected_machine();
            std::string    sel_id   = selected ? selected->get_dev_id() : "";

            json devices = json::array();
            std::unordered_set<std::string> seen;
            for (const auto &kv : dm->get_my_machine_list()) {
                if (!kv.second) continue;
                seen.insert(kv.first);
                devices.push_back(summarize_machine(kv.second, kv.first == sel_id, false));
            }
            for (const auto &kv : dm->get_local_machinelist()) {
                if (!kv.second || seen.count(kv.first)) continue;
                devices.push_back(summarize_machine(kv.second, kv.first == sel_id, false));
            }
            return json{{"selectedDevId", sel_id}, {"count", devices.size()}, {"devices", devices}};
        });
    }

    if (method == "device.select") {
        std::string dev_id = params.value("devId", "");
        if (dev_id.empty()) throw std::runtime_error("device.select requires devId");
        return run_on_gui_thread([dev_id]() -> json {
            DeviceManager *dm = require_device_manager();
            bool ok = dm->set_selected_machine(dev_id);
            MachineObject *sel = dm->get_selected_machine();
            return json{{"selected", ok}, {"device", summarize_machine(sel, true, false)}};
        });
    }

    if (method == "device.control") {
        std::string action = to_lower(params.value("action", ""));
        return run_on_gui_thread([action, params]() -> json {
            DeviceManager *dm  = require_device_manager();
            MachineObject *dev = dm->get_selected_machine();
            if (!dev) throw std::runtime_error("No printer selected in Bambu Studio. Call device_select first.");

            if (action == "status") {
                return summarize_machine(dev, true, false);
            }
            if (action == "camera_info") {
                return summarize_machine(dev, true, true);
            }
            if (action == "camera_close" || action == "stop_camera" || action == "disable_recording") {
                bool disable_rec  = params.value("disableRecording", true);
                bool disable_tl   = params.value("disableTimelapse", false);
                bool turn_off_lgt = params.value("turnOffLight", false);
                json res = enforce_camera_close(dev, disable_rec, disable_tl, turn_off_lgt);
                res["action"] = "camera_close";
                return res;
            }
            if (action == "pause") {
                int rc = dev->command_task_pause();
                return json{{"action", "pause"}, {"rc", rc}};
            }
            if (action == "resume") {
                int rc = dev->command_task_resume();
                return json{{"action", "resume"}, {"rc", rc}};
            }
            if (action == "stop") {
                int rc = dev->command_task_abort();
                return json{{"action", "stop"}, {"rc", rc}};
            }
            if (action == "set_bed_temp") {
                int temp = params.value("temp", 0);
                int rc   = dev->command_set_bed(temp);
                return json{{"action", "set_bed_temp"}, {"temp", temp}, {"rc", rc}};
            }
            if (action == "set_nozzle_temp") {
                int temp = params.value("temp", 0);
                int rc   = dev->command_set_nozzle(temp);
                return json{{"action", "set_nozzle_temp"}, {"temp", temp}, {"rc", rc}};
            }
            if (action == "light_on") {
                if (!dev->GetLamp()) throw std::runtime_error("Printer has no chamber lamp controller.");
                dev->GetLamp()->CtrlSetChamberLight(DevLamp::LIGHT_EFFECT_ON);
                return json{{"action", "light_on"}, {"lightOn", true}};
            }
            if (action == "light_off") {
                if (!dev->GetLamp()) throw std::runtime_error("Printer has no chamber lamp controller.");
                dev->GetLamp()->CtrlSetChamberLight(DevLamp::LIGHT_EFFECT_OFF);
                return json{{"action", "light_off"}, {"lightOn", false}};
            }
            // --- Filament Load / Unload / Extrude / Retract / Purge ---
            if (action == "load_filament") {
                std::string ams_id  = params.contains("amsId") ? json_value_to_config_string(params["amsId"]) : "0";
                std::string slot_id = params.contains("slotId") ? json_value_to_config_string(params["slotId"]) : "0";
                int old_temp = params.value("oldTemp", 220);
                int new_temp = params.value("newTemp", 220);
                bool temp_check = params.value("tempCheck", true);
                int rc = dev->command_ams_change_filament(true, ams_id, slot_id, old_temp, new_temp, std::nullopt, temp_check);
                return json{{"action", "load_filament"}, {"amsId", ams_id}, {"slotId", slot_id}, {"newTemp", new_temp}, {"rc", rc}};
            }
            if (action == "unload_filament") {
                std::string ams_id  = params.contains("amsId") ? json_value_to_config_string(params["amsId"]) : "0";
                std::string slot_id = params.contains("slotId") ? json_value_to_config_string(params["slotId"]) : "0";
                int old_temp = params.value("oldTemp", 220);
                int new_temp = params.value("newTemp", 220);
                bool temp_check = params.value("tempCheck", true);
                int rc = dev->command_ams_change_filament(false, ams_id, slot_id, old_temp, new_temp, std::nullopt, temp_check);
                return json{{"action", "unload_filament"}, {"amsId", ams_id}, {"slotId", slot_id}, {"rc", rc}};
            }
            if (action == "extrude" || action == "retract") {
                double amount = std::abs(params.value("amount", 10.0));
                if (action == "retract") amount = -amount;
                int speed = params.value("speed", 300);
                int nozzle_id = params.value("nozzleId", 0);
                int rc = 0;
                if (params.contains("temp") && params["temp"].is_number_integer() && params["temp"].get<int>() > 0) {
                    dev->command_set_nozzle(params["temp"].get<int>());
                }
                if (auto axis = dev->GetAxis()) {
                    rc = axis->Ctrl_Axis("E", amount, 1.0, speed);
                } else {
                    rc = dev->command_extruder_control(nozzle_id, amount);
                }
                return json{{"action", action}, {"amountMm", amount}, {"speed", speed}, {"rc", rc}};
            }
            if (action == "purge") {
                int temp = params.value("temp", 220);
                double amount = std::abs(params.value("amount", 50.0));
                int speed = params.value("speed", 250);
                bool cool_after = params.value("coolAfter", false);
                std::ostringstream gc;
                gc << "M109 S" << temp << "\n"
                   << "M83\n"
                   << "G1 E" << amount << " F" << speed << "\n";
                if (cool_after) gc << "M104 S0\n";
                int rc = dev->publish_gcode(gc.str());
                return json{{"action", "purge"}, {"temp", temp}, {"amountMm", amount}, {"speed", speed}, {"coolAfter", cool_after}, {"rc", rc}};
            }
            // --- Motion: Home & Move Axis ---
            if (action == "home") {
                auto axis = dev->GetAxis();
                if (!axis) throw std::runtime_error("Printer has no axis controller.");
                int rc = axis->Ctrl_GoHome();
                return json{{"action", "home"}, {"rc", rc}};
            }
            if (action == "move_axis") {
                auto axis = dev->GetAxis();
                if (!axis) throw std::runtime_error("Printer has no axis controller.");
                std::string ax = params.value("axis", "Z");
                double dist = params.value("distance", 10.0);
                int speed = params.value("speed", 3000);
                int rc = axis->Ctrl_Axis(ax, dist, 1.0, speed);
                return json{{"action", "move_axis"}, {"axis", ax}, {"distance", dist}, {"speed", speed}, {"rc", rc}};
            }
            // --- Fans, Chamber Temp & Speed ---
            if (action == "set_fan") {
                DevFan *fan = dev->GetFan();
                if (!fan) throw std::runtime_error("Printer has no fan controller.");
                std::string which = to_lower(params.value("fan", "part"));
                int percent = std::clamp(params.value("percent", 100), 0, 100);
                int ftype = DevFan::COOLING_FAN;
                if (which == "aux" || which == "big")           ftype = DevFan::BIG_COOLING_FAN;
                else if (which == "chamber" || which == "exhaust") ftype = DevFan::CHAMBER_FAN;
                int rc = fan->command_control_fan(ftype, percent);
                return json{{"action", "set_fan"}, {"fan", which}, {"percent", percent}, {"rc", rc}};
            }
            if (action == "set_chamber_temp") {
                auto chamber = dev->GetChamber();
                if (!chamber) throw std::runtime_error("Printer has no chamber heater controller.");
                int temp = params.value("temp", 0);
                int rc = chamber->CtrlSetChamberTemp(temp);
                return json{{"action", "set_chamber_temp"}, {"temp", temp}, {"rc", rc}};
            }
            if (action == "set_speed") {
                std::string lvl_s = to_lower(params.value("level", "standard"));
                DevPrintingSpeedLevel lvl = SPEED_LEVEL_NORMAL;
                if (lvl_s == "silent" || lvl_s == "silence" || lvl_s == "1")        lvl = SPEED_LEVEL_SILENCE;
                else if (lvl_s == "standard" || lvl_s == "normal" || lvl_s == "2")  lvl = SPEED_LEVEL_NORMAL;
                else if (lvl_s == "sport" || lvl_s == "rapid" || lvl_s == "3")      lvl = SPEED_LEVEL_RAPID;
                else if (lvl_s == "ludicrous" || lvl_s == "rampage" || lvl_s == "4") lvl = SPEED_LEVEL_RAMPAGE;
                else throw std::runtime_error("Unknown speed level: " + lvl_s + " (use silent, standard, sport, ludicrous)");
                int rc = dev->command_set_printing_speed(lvl);
                return json{{"action", "set_speed"}, {"level", lvl_s}, {"rc", rc}};
            }
            // --- Print Recovery, AMS, Calibration, Nozzle, Raw G-code ---
            if (action == "skip_objects") {
                std::vector<int> ids;
                if (params.contains("partIds") && params["partIds"].is_array()) {
                    for (const auto &v : params["partIds"]) ids.push_back(v.get<int>());
                }
                if (ids.empty()) throw std::runtime_error("skip_objects requires non-empty partIds array");
                int rc = dev->command_task_partskip(ids);
                return json{{"action", "skip_objects"}, {"partIds", ids}, {"rc", rc}};
            }
            if (action == "ams_refresh_rfid") {
                int ams_id  = params.value("amsId", 0);
                int slot_id = params.value("slotId", 0);
                dev->command_ams_refresh_rfid2(ams_id, slot_id, 0);
                return json{{"action", "ams_refresh_rfid"}, {"amsId", ams_id}, {"slotId", slot_id}, {"ok", true}};
            }
            if (action == "ams_stop_drying") {
                int rc = dev->command_ams_drying_stop();
                return json{{"action", "ams_stop_drying"}, {"rc", rc}};
            }
            if (action == "calibrate") {
                bool vibration   = params.value("vibration", true);
                bool bed_level   = params.value("bedLeveling", true);
                bool xcam_cali   = params.value("xcamCali", false);
                bool motor_noise = params.value("motorNoise", false);
                bool nozzle_cali = params.value("nozzleCali", false);
                bool bed_cali    = params.value("bedCali", false);
                bool clump_cali  = params.value("clumpCali", false);
                int rc = dev->command_start_calibration(vibration, bed_level, xcam_cali, motor_noise, nozzle_cali, bed_cali, clump_cali);
                return json{{"action", "calibrate"}, {"vibration", vibration}, {"bedLeveling", bed_level}, {"motorNoise", motor_noise}, {"rc", rc}};
            }
            if (action == "set_nozzle") {
                std::string ntype = params.value("nozzleType", "stainless_steel");
                float diam = params.value("diameter", 0.4f);
                json cmd = {
                    {"system", {
                        {"command", "set_accessories"},
                        {"accessory_type", "nozzle"},
                        {"nozzle_type", ntype},
                        {"nozzle_diameter", diam}
                    }}
                };
                int rc = dev->publish_json(cmd);
                return json{{"action", "set_nozzle"}, {"nozzleType", ntype}, {"diameter", diam}, {"rc", rc}};
            }
            if (action == "stop_buzzer") {
                int rc = dev->command_stop_buzzer();
                return json{{"action", "stop_buzzer"}, {"rc", rc}};
            }
            if (action == "send_gcode") {
                std::string gcode = params.value("gcode", "");
                if (gcode.empty()) throw std::runtime_error("send_gcode requires non-empty gcode string");
                int rc = dev->publish_gcode(gcode);
                return json{{"action", "send_gcode"}, {"gcode", gcode}, {"rc", rc}};
            }
            throw std::runtime_error("Unknown device.control action: " + action);
        });
    }

    return json{{"__rpc_error__", {{"code", -32601}, {"message", "Method not found: " + method}}}};
}

struct NativeToolSpec {
    std::string name;
    std::string group;
    std::string rpc_method;
    std::string description;
    json        input_schema;
    bool        read_only{false};
    bool        destructive{false};
    bool        idempotent{false};
};

const std::vector<NativeToolSpec> &native_tool_catalog()
{
    static const json kNumArr = {{"type", "array"}, {"items", {{"type", "number"}}}};
    static const json kNumArr2D = {{"type", "array"}, {"items", kNumArr}};
    static const json kStrArr = {{"type", "array"}, {"items", {{"type", "string"}}}};
    static const json kBoolOrStr = {{"oneOf", json::array({{{"type", "boolean"}}, {{"type", "string"}, {"enum", {"on", "off", "auto"}}}})}};

    static const std::vector<NativeToolSpec> kCatalog = {
        {"studio_status", "studio", "studio.status",
         "Query live Bambu Studio state: version, project, active tab, plate/object counts, active presets, connected printer hardware (model/nozzle/temps/progress/layers), and nozzleMismatch.",
         json{{"type", "object"}, {"properties", json::object()}}, true, false, true},
        {"studio_tab", "studio", "studio.set_tab",
         "Switch active Bambu Studio tab (prepare, preview, device, calibration, project).",
         json{{"type", "object"}, {"properties", {{"tab", {{"type", "string"}, {"enum", {"prepare", "preview", "device", "calibration", "project"}}}}}}, {"required", {"tab"}}}, false, false, true},
        {"studio_undo", "studio", "studio.undo", "Undo last edit in Bambu Studio.",
         json{{"type", "object"}, {"properties", json::object()}}, false, false, false},
        {"studio_redo", "studio", "studio.redo", "Redo last undone edit in Bambu Studio.",
         json{{"type", "object"}, {"properties", json::object()}}, false, false, false},
        {"studio_assembly_view", "studio", "studio.assembly_view", "Enter or exit Assembly View (exploded view) and optionally set explosionRatio (1.0-3.0).",
         json{{"type", "object"}, {"properties", {{"enabled", {{"type", "boolean"}}}, {"explosionRatio", {{"type", "number"}}}}}}, false, false, true},

        {"project_new", "project", "project.new", "Create a new blank project in Bambu Studio.",
         json{{"type", "object"}, {"properties", json::object()}}, false, true, false},
        {"project_open", "project", "project.open", "Open a .3mf or .stl file into the live Bambu Studio window.",
         json{{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}}}, {"required", {"path"}}}, false, false, false},
        {"project_save", "project", "project.save", "Save the current project inside Bambu Studio.",
         json{{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}}}}, false, false, true},
        {"project_export", "project", "project.export", "Export current project headlessly as 3mf, gcode_3mf, or stl.",
         json{{"type", "object"}, {"properties", {{"path", {{"type", "string"}}}, {"format", {{"type", "string"}, {"enum", {"3mf", "gcode_3mf", "stl"}}}}}}, {"required", {"path"}}}, false, false, true},

        {"scene_list", "scene", "scene.list", "List plates and objects in the live Bambu Studio scene.",
         json{{"type", "object"}, {"properties", {{"plateIndex", {{"type", "number"}}}}}}, true, false, true},
        {"plate_add", "scene", "plate.add", "Add a new build plate.",
         json{{"type", "object"}, {"properties", json::object()}}, false, false, false},
        {"plate_delete", "scene", "plate.delete", "Delete a build plate (1-based plateIndex).",
         json{{"type", "object"}, {"properties", {{"plateIndex", {{"type", "number"}}}}}}, false, true, false},
        {"plate_select", "scene", "plate.select", "Select active build plate (1-based plateIndex).",
         json{{"type", "object"}, {"properties", {{"plateIndex", {{"type", "number"}}}}}, {"required", {"plateIndex"}}}, false, false, true},
        {"plate_arrange", "scene", "plate.arrange", "Auto-arrange objects on the plate.",
         json{{"type", "object"}, {"properties", {{"plateIndex", {{"type", "number"}}}}}}, false, false, false},
        {"model_import", "scene", "model.import", "Import STL/OBJ/3MF file(s) onto the plate.",
         json{{"type", "object"}, {"properties", {{"paths", kStrArr}, {"plateIndex", {{"type", "number"}}}, {"arrange", {{"type", "boolean"}}}}}, {"required", {"paths"}}}, false, false, false},
        {"model_add_primitive", "scene", "model.add_primitive", "Create a cube/cylinder/sphere/cone primitive.",
         json{{"type", "object"}, {"properties", {{"shape", {{"type", "string"}, {"enum", {"cube", "cylinder", "sphere", "cone"}}}}, {"name", {{"type", "string"}}}, {"size", kNumArr}, {"position", kNumArr}}}, {"required", {"shape"}}}, false, false, false},
        {"model_transform", "scene", "model.transform", "Transform, assign extruder, layOnBed, or delete object(s).",
         json{{"type", "object"}, {"properties", {
             {"target", {{"oneOf", json::array({{{"type", "integer"}}, {{"type", "string"}}})}}},
             {"translate", kNumArr}, {"position", kNumArr}, {"rotate", kNumArr},
             {"scale", {{"oneOf", json::array({{{"type", "number"}}, kNumArr})}}},
             {"layOnBed", {{"type", "boolean"}}}, {"extruder", {{"type", "number"}}}, {"delete", {{"type", "boolean"}}}
         }}, {"required", {"target"}}}, false, true, false},
        {"model_action", "scene", "model.action", "Run orient, clone, center, mirror, split (to objects), split_parts (to parts), lay_on_face (by face or normal), or Z-cut on model(s).",
         json{{"type", "object"}, {"properties", {{"action", {{"type", "string"}, {"enum", {"orient", "clone", "center", "mirror", "split", "split_parts", "lay_on_face", "cut"}}}}, {"objectIndex", {{"type", "number"}}}, {"volumeIndex", {{"type", "number"}}}, {"axis", {{"type", "string"}, {"enum", {"x", "y", "z"}}}}, {"face", {{"type", "string"}}}, {"normal", kNumArr}, {"z", {{"type", "number"}}}, {"keepUpper", {{"type", "boolean"}}}, {"keepLower", {{"type", "boolean"}}}}}, {"required", {"action"}}}, false, false, false},
        {"model_variable_layer_height", "scene", "model.variable_layer_height", "Variable layer height: adaptive, smooth, set_profile, reset, or get.",
         json{{"type", "object"}, {"properties", {{"action", {{"type", "string"}, {"enum", {"adaptive", "smooth", "set_profile", "reset", "get"}}}}, {"objectIndex", {{"type", "number"}}}, {"quality", {{"type", "number"}}}, {"smoothRadius", {{"type", "number"}}}, {"keepMin", {{"type", "boolean"}}}, {"points", kNumArr2D}}}}, false, false, false},
        {"model_boolean", "scene", "model.boolean", "Mesh boolean operation (union, difference, intersection) on 2+ objects.",
         json{{"type", "object"}, {"properties", {{"operation", {{"type", "string"}, {"enum", {"union", "difference", "intersection"}}}}, {"objectIndices", kNumArr}, {"deleteInputs", {{"type", "boolean"}}}, {"name", {{"type", "string"}}}}}, {"required", {"operation", "objectIndices"}}}, false, true, false},
        {"model_assemble", "scene", "model.assemble", "Assemble two objects: face_to_face, point_to_point, center alignment, or merge into multi-part object.",
         json{{"type", "object"}, {"properties", {{"mode", {{"type", "string"}, {"enum", {"face_to_face", "point_to_point", "center", "merge"}}}}, {"sourceIndex", {{"type", "number"}}}, {"targetIndex", {{"type", "number"}}}, {"sourceFace", {{"type", "string"}}}, {"targetFace", {{"type", "string"}}}, {"gap", {{"type", "number"}}}, {"centerAlign", {{"type", "boolean"}}}, {"sourcePoint", kNumArr}, {"targetPoint", kNumArr}, {"alignX", {{"type", "boolean"}}}, {"alignY", {{"type", "boolean"}}}, {"alignZ", {{"type", "boolean"}}}}}, {"required", {"sourceIndex", "targetIndex"}}}, false, false, false},
        {"model_add_text", "scene", "model.add_text", "Add 3D text shape standalone or embossed/engraved onto an object face.",
         json{{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}, {"font", {{"type", "string"}}}, {"size", {{"type", "number"}}}, {"thickness", {{"type", "number"}}}, {"bold", {{"type", "boolean"}}}, {"italic", {{"type", "boolean"}}}, {"engrave", {{"type", "boolean"}}}, {"embedDepth", {{"type", "number"}}}, {"objectIndex", {{"type", "number"}}}, {"face", {{"type", "string"}}}, {"position", kNumArr}}}, {"required", {"text"}}}, false, false, false},
        {"model_paint", "scene", "model.paint", "Paint facets for color (MMU), support, seam, or fuzzy_skin by height_range, overhang, direction, sphere, box, all, or clear.",
         json{{"type", "object"}, {"properties", {{"tool", {{"type", "string"}, {"enum", {"color", "support", "seam", "fuzzy_skin"}}}}, {"action", {{"type", "string"}, {"enum", {"clear", "height_range", "sphere", "box", "overhang", "direction", "all"}}}}, {"objectIndex", {{"type", "number"}}}, {"volumeIndex", {{"type", "number"}}}, {"extruder", {{"type", "number"}}}, {"state", {{"type", "string"}, {"enum", {"enforcer", "blocker", "erase"}}}}, {"zMin", {{"type", "number"}}}, {"zMax", {{"type", "number"}}}, {"overhangAngle", {{"type", "number"}}}, {"normal", kNumArr}, {"angleTolerance", {{"type", "number"}}}, {"center", kNumArr}, {"points", kNumArr2D}, {"radius", {{"type", "number"}}}, {"min", kNumArr}, {"max", kNumArr}}}, {"required", {"tool", "action"}}}, false, false, false},
        {"model_brim_ears", "scene", "model.brim_ears", "Manage Brim Ears: auto-generate on sharp corners, add at XY points, list, or clear.",
         json{{"type", "object"}, {"properties", {{"action", {{"type", "string"}, {"enum", {"auto", "add", "clear", "list"}}}}, {"objectIndex", {{"type", "number"}}}, {"radius", {{"type", "number"}}}, {"maxAngle", {{"type", "number"}}}, {"points", kNumArr2D}}}}, false, false, false},
        {"model_measure", "scene", "model.measure", "Measure object dimensions/volume/area, distance/clearance between points or objects, or angle between vectors.",
         json{{"type", "object"}, {"properties", {{"mode", {{"type", "string"}, {"enum", {"object", "distance", "angle"}}}}, {"objectIndex", {{"type", "number"}}}, {"objectA", {{"type", "number"}}}, {"objectB", {{"type", "number"}}}, {"pointA", kNumArr}, {"pointB", kNumArr}, {"vectorA", kNumArr}, {"vectorB", kNumArr}}}}, true, false, true},

        {"preset_list", "preset", "preset.list", "List machine, process, or filament presets.",
         json{{"type", "object"}, {"properties", {{"kind", {{"type", "string"}, {"enum", {"machine", "process", "filament"}}}}, {"query", {{"type", "string"}}}, {"compatibleOnly", {{"type", "boolean"}}}}}, {"required", {"kind"}}}, true, false, true},
        {"preset_select", "preset", "preset.select", "Switch active machine, process, or filament preset live.",
         json{{"type", "object"}, {"properties", {{"kind", {{"type", "string"}, {"enum", {"machine", "process", "filament"}}}}, {"name", {{"type", "string"}}}, {"filamentIndex", {{"type", "number"}}}}}, {"required", {"kind", "name"}}}, false, false, true},
        {"preset_save", "preset", "preset.save", "Save edited preset as a named user preset.",
         json{{"type", "object"}, {"properties", {{"kind", {{"type", "string"}, {"enum", {"machine", "process", "filament"}}}}, {"name", {{"type", "string"}}}}}, {"required", {"name"}}}, false, false, true},
        {"param_get", "preset", "param.get", "Read process, filament, machine, or per-object parameters.",
         json{{"type", "object"}, {"properties", {{"scope", {{"type", "string"}, {"enum", {"process", "filament", "machine", "object"}}}}, {"keys", kStrArr}, {"query", {{"type", "string"}}}, {"objectIndex", {{"type", "number"}}}, {"changedOnly", {{"type", "boolean"}}}}}}, true, false, true},
        {"param_set", "preset", "param.set", "Modify process, filament, machine, or per-object parameters live.",
         json{{"type", "object"}, {"properties", {{"scope", {{"type", "string"}, {"enum", {"process", "filament", "machine", "object"}}}}, {"params", {{"type", "object"}}}, {"objectIndex", {{"type", "number"}}}}}, {"required", {"params"}}}, false, false, true},
        {"filament_manage", "preset", "filament.manage", "Manage filament count, colors, AMS mapping, or bed type.",
         json{{"type", "object"}, {"properties", {{"action", {{"type", "string"}, {"enum", {"set_count", "set_color", "set_ams_map", "set_bed_type"}}}}, {"count", {{"type", "number"}}}, {"index", {{"type", "number"}}}, {"color", {{"type", "string"}}}, {"mapping", kNumArr}, {"bedType", {{"type", "string"}}}}}, {"required", {"action"}}}, false, false, true},

        {"plate_slice", "slice", "plate.slice", "Slice active or specified plate and return print time, filament grams, and layer count.",
         json{{"type", "object"}, {"properties", {{"plateIndex", {{"type", "number"}}}, {"wait", {{"type", "boolean"}}}, {"timeoutMs", {{"type", "number"}}}}}}, false, false, true},
        {"plate_check", "slice", "plate.check", "Pre-print hardware, nozzle mismatch, slice readiness, and SD card usage inspection (warns at >= 70% SD usage).",
         json{{"type", "object"}, {"properties", json::object()}}, true, false, true},
        {"plate_print", "slice", "plate.print", "Select 'Print plate' and open the native Print Plate dialog (action='dialog', default) with requested print options pre-configured, then confirm clicking Send (action='confirm') after the user approves in session, or cancel (action='cancel'). Also supports headless action='print' (upload & start) or action='send' (upload to SD card only). IMPORTANT WORKFLOW: 1) Call plate_check first (warn & ask to clean if SD card >=70%); 2) Call action='dialog' with any requested print options; 3) Ask the user in session to confirm printing (showing parameters); 4) Only call action='confirm' after user confirms.",
         json{{"type", "object"}, {"properties", {{"plateIndex", {{"type", "number"}}}, {"action", {{"type", "string"}, {"enum", {"dialog", "confirm", "cancel", "print", "send"}}, {"default", "dialog"}}}, {"projectName", {{"type", "string"}}}, {"bedLeveling", kBoolOrStr}, {"flowCali", kBoolOrStr}, {"timelapse", kBoolOrStr}, {"nozzleOffsetCali", kBoolOrStr}, {"useAms", {{"type", "boolean"}}}, {"amsMapping", kNumArr}}}}, false, true, false},

        {"calib_run", "calib", "calib.run", "Generate OrcaSlicer calibration plate (flowrate, pa_line, pa_pattern, pa_tower, temp, max_vol_speed, retraction, vfa) while preserving active filament preset.",
         json{{"type", "object"}, {"properties", {{"kind", {{"type", "string"}, {"enum", {"flowrate", "pa_line", "pa_pattern", "pa_tower", "temp", "max_vol_speed", "retraction", "vfa"}}}}, {"pass", {{"type", "number"}}}, {"start", {{"type", "number"}}}, {"end", {{"type", "number"}}}, {"step", {{"type", "number"}}}, {"extruder", {{"type", "number"}}}, {"printNumbers", {{"type", "boolean"}}}}}, {"required", {"kind"}}}, false, false, false},
        {"calib_apply", "calib", "calib.apply", "Apply measured calibration results (flowModifier/flowRatio, pressureAdvance, nozzleTemp, bedTemp, retractionLength, maxVolumetricSpeed) to active filament preset and optionally save as a named user preset.",
         json{{"type", "object"}, {"properties", {{"flowModifier", {{"type", "number"}}}, {"flowRatio", {{"type", "number"}}}, {"pressureAdvance", {{"type", "number"}}}, {"nozzleTemp", {{"type", "number"}}}, {"initialNozzleTemp", {{"type", "number"}}}, {"bedTemp", {{"type", "number"}}}, {"initialBedTemp", {{"type", "number"}}}, {"retractionLength", {{"type", "number"}}}, {"maxVolumetricSpeed", {{"type", "number"}}}, {"savePresetAs", {{"type", "string"}}}}}}, false, false, true},

        {"device_list", "device", "device.list", "List printers with real hardware model, installed nozzle diameter/material/flow, temps, progress, layers, and camera readiness.",
         json{{"type", "object"}, {"properties", json::object()}}, true, false, true},
        {"device_select", "device", "device.select", "Select active printer by devId.",
         json{{"type", "object"}, {"properties", {{"devId", {{"type", "string"}}}}}, {"required", {"devId"}}}, false, false, true},
        {"device_control", "device", "device.control", "Inspect status (progress/layers/nozzle/temps/fans/chamber/axis/lightOn/cameraRecording/sdcard) or control printer: status, camera_close (immediately stop liveview & disable SD-card recording), pause, resume, stop, set_bed_temp, set_nozzle_temp, set_chamber_temp, light_on, light_off, load_filament, unload_filament, extrude, retract, purge, home, move_axis, set_fan, set_speed, skip_objects, ams_refresh_rfid, ams_stop_drying, calibrate, set_nozzle, stop_buzzer, send_gcode.",
         json{{"type", "object"}, {"properties", {
             {"action", {{"type", "string"}, {"enum", {"status", "camera_close", "pause", "resume", "stop", "set_bed_temp", "set_nozzle_temp", "set_chamber_temp", "light_on", "light_off", "load_filament", "unload_filament", "extrude", "retract", "purge", "home", "move_axis", "set_fan", "set_speed", "skip_objects", "ams_refresh_rfid", "ams_stop_drying", "calibrate", "set_nozzle", "stop_buzzer", "send_gcode"}}}},
             {"disableRecording", {{"type", "boolean"}}}, {"disableTimelapse", {{"type", "boolean"}}}, {"turnOffLight", {{"type", "boolean"}}},
             {"temp", {{"type", "number"}}}, {"oldTemp", {{"type", "number"}}}, {"newTemp", {{"type", "number"}}},
             {"amsId", {{"oneOf", json::array({{{"type", "integer"}}, {{"type", "string"}}})}}},
             {"slotId", {{"oneOf", json::array({{{"type", "integer"}}, {{"type", "string"}}})}}},
             {"amount", {{"type", "number"}}}, {"speed", {{"type", "number"}}}, {"coolAfter", {{"type", "boolean"}}},
             {"axis", {{"type", "string"}, {"enum", {"X", "Y", "Z", "E"}}}}, {"distance", {{"type", "number"}}},
             {"fan", {{"type", "string"}, {"enum", {"part", "aux", "chamber"}}}}, {"percent", {{"type", "number"}}},
             {"level", {{"type", "string"}, {"enum", {"silent", "standard", "sport", "ludicrous"}}}},
             {"partIds", kNumArr},
             {"vibration", {{"type", "boolean"}}}, {"bedLeveling", {{"type", "boolean"}}}, {"motorNoise", {{"type", "boolean"}}},
             {"nozzleType", {{"type", "string"}}}, {"diameter", {{"type", "number"}}},
             {"gcode", {{"type", "string"}}}
         }}, {"required", {"action"}}}, false, true, false},
    };
    return kCatalog;
}

bool group_enabled(const McpConfig &cfg, const std::string &group)
{
    auto it = cfg.groups.find(group);
    return it == cfg.groups.end() ? true : it->second;
}

} // namespace

McpRpcServer &McpRpcServer::instance()
{
    static McpRpcServer s_instance;
    return s_instance;
}

bool McpRpcServer::is_headless_rpc_active()
{
    return g_headless_rpc_active.load();
}

void McpRpcServer::set_headless_rpc_active(bool active)
{
    g_headless_rpc_active.store(active);
}

McpRpcServer::McpRpcServer()
{
    load_config();
}

McpRpcServer::~McpRpcServer()
{
    stop();
}

std::string McpRpcServer::config_file_path() const
{
    return (boost::filesystem::path(Slic3r::data_dir()) / "mcp_config.json").string();
}

void McpRpcServer::load_config()
{
    std::lock_guard<std::mutex> lk(m_cfg_mutex);
    try {
        std::ifstream ifs(config_file_path());
        if (!ifs.is_open()) return;
        json j = json::parse(ifs);
        if (j.contains("auto_start") && j["auto_start"].is_boolean()) m_config.auto_start = j["auto_start"].get<bool>();
        if (j.contains("http_port") && j["http_port"].is_number_integer()) {
            int p = j["http_port"].get<int>();
            if (p >= 1024 && p <= 65535) m_config.http_port = p;
        }
        if (j.contains("groups") && j["groups"].is_object()) {
            for (auto it = j["groups"].begin(); it != j["groups"].end(); ++it) {
                if (it.value().is_boolean()) m_config.groups[it.key()] = it.value().get<bool>();
            }
        }
    } catch (...) {
        // Keep defaults on unreadable config
    }
}

void McpRpcServer::save_config_locked() const
{
    try {
        json j{
            {"auto_start", m_config.auto_start},
            {"http_port", m_config.http_port},
            {"groups", m_config.groups}
        };
        std::ofstream ofs(config_file_path(), std::ios::trunc);
        if (ofs.is_open()) ofs << j.dump(2);
    } catch (...) {
    }
}

McpConfig McpRpcServer::get_config() const
{
    std::lock_guard<std::mutex> lk(m_cfg_mutex);
    return m_config;
}

void McpRpcServer::set_config(const McpConfig &cfg)
{
    bool port_changed = false;
    {
        std::lock_guard<std::mutex> lk(m_cfg_mutex);
        port_changed = (cfg.http_port != m_config.http_port);
        m_config = cfg;
        if (m_config.http_port < 1024 || m_config.http_port > 65535) m_config.http_port = 28765;
        save_config_locked();
    }
    m_tools_revision.fetch_add(1);
    if (port_changed && m_running.load()) {
        restart();
    }
}

std::string McpRpcServer::endpoint_url() const
{
    std::lock_guard<std::mutex> lk(m_cfg_mutex);
    return "http://127.0.0.1:" + std::to_string(m_config.http_port) + "/mcp";
}

size_t McpRpcServer::enabled_tool_count() const
{
    McpConfig cfg = get_config();
    size_t n = 0;
    for (const auto &t : native_tool_catalog()) {
        if (group_enabled(cfg, t.group)) ++n;
    }
    return n;
}

void McpRpcServer::start_if_enabled()
{
    if (get_config().auto_start) start();
}

void McpRpcServer::start()
{
    if (m_running.exchange(true)) return;
    const char *env_pipe = std::getenv("BAMBU_STUDIO_PIPE");
    m_pipe_name = (env_pipe && *env_pipe) ? std::string(env_pipe) : std::string(kDefaultPipeName);
#ifdef _WIN32
    m_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
#endif
    m_pipe_thread = std::thread(&McpRpcServer::pipe_loop, this);
    m_http_thread = std::thread(&McpRpcServer::http_loop, this);
    BOOST_LOG_TRIVIAL(info) << "McpRpcServer started (pipe=" << m_pipe_name << ", http=" << endpoint_url() << ")";
}

void McpRpcServer::stop()
{
    if (!m_running.exchange(false)) return;
#ifdef _WIN32
    if (m_stop_event) SetEvent(static_cast<HANDLE>(m_stop_event));
#endif
    if (m_pipe_thread.joinable()) m_pipe_thread.join();
    if (m_http_thread.joinable()) m_http_thread.join();
    // Wait briefly for any detached HTTP worker threads to unwind cleanly.
    auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (m_active_http_workers.load() > 0 && std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
#ifdef _WIN32
    if (m_stop_event) {
        CloseHandle(static_cast<HANDLE>(m_stop_event));
        m_stop_event = nullptr;
    }
#endif
    BOOST_LOG_TRIVIAL(info) << "McpRpcServer stopped";
}

void McpRpcServer::restart()
{
    stop();
    start();
}

void McpRpcServer::refresh_tools()
{
    m_tools_revision.fetch_add(1);
    BOOST_LOG_TRIVIAL(info) << "McpRpcServer tools refreshed (rev=" << m_tools_revision.load() << ", enabled=" << enabled_tool_count() << ")";
}

std::string McpRpcServer::handle_rpc_line(const std::string &line)
{
    json req;
    try {
        req = json::parse(line);
    } catch (const std::exception &ex) {
        return make_error(nullptr, -32700, std::string("Parse error: ") + ex.what()).dump() + "\n";
    }

    json        id     = req.contains("id") ? req["id"] : json(nullptr);
    std::string method = req.value("method", "");
    json        params = req.contains("params") && req["params"].is_object() ? req["params"] : json::object();

    try {
        json res = dispatch_method(method, params, m_pipe_name);
        return make_result(id, res).dump() + "\n";
    } catch (const std::exception &ex) {
        return make_error(id, -32000, ex.what()).dump() + "\n";
    }
}

std::string McpRpcServer::handle_mcp_request(const std::string &body)
{
    json req;
    try {
        req = json::parse(body);
    } catch (const std::exception &ex) {
        return make_error(nullptr, -32700, std::string("Parse error: ") + ex.what()).dump();
    }

    bool        is_notification = !req.contains("id") || req["id"].is_null();
    json        id              = req.contains("id") ? req["id"] : json(nullptr);
    std::string method          = req.value("method", "");
    json        params          = req.contains("params") && req["params"].is_object() ? req["params"] : json::object();

    if (method == "initialize") {
        std::string proto = params.value("protocolVersion", "2024-11-05");
        return json{
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", {
                {"protocolVersion", proto},
                {"capabilities", {{"tools", {{"listChanged", true}}}}},
                {"serverInfo", {{"name", "bambu-studio-native-mcp"}, {"version", SLIC3R_VERSION}}},
                {"instructions", "Native embedded Bambu Studio MCP server. CAMERA & SD CARD DISCIPLINE: Never enable long-running camera recording or leave liveview open (which can fill/corrupt the printer SD card). After any camera use, immediately call device_control(action='camera_close') to close liveview and disable continuous SD-card recording, and keep timelapse off unless explicitly requested. PRINT WORKFLOW RULES: (1) Before printing, call plate_check to inspect hardware state, nozzle mismatch, camera recording state, and SD card usage; if SD card >=70%, warn the user and ask whether to clean historical SD card files first. (2) Pre-configure any requested print options and open the native Print Plate dialog via plate_print(action='dialog'). (3) Always ask the user in session to confirm printing (listing key parameters). (4) Only after user confirms, call plate_print(action='confirm') to click Send in the native Print Plate dialog (or action='cancel' if declined)."}
            }}
        }.dump();
    }
    if (is_notification || method == "notifications/initialized" || method == "initialized" ||
        method.rfind("notifications/", 0) == 0) {
        return "";
    }
    if (method == "ping") {
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}}.dump();
    }
    if (method == "tools/list") {
        McpConfig cfg = get_config();
        json list = json::array();
        for (const auto &t : native_tool_catalog()) {
            if (!group_enabled(cfg, t.group)) continue;
            list.push_back(json{
                {"name", t.name},
                {"description", t.description},
                {"inputSchema", t.input_schema},
                {"annotations", {
                    {"readOnlyHint", t.read_only},
                    {"destructiveHint", t.destructive},
                    {"idempotentHint", t.idempotent}
                }}
            });
        }
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", list}}}}.dump();
    }
    if (method == "tools/call") {
        std::string name = params.value("name", "");
        json        args = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
        McpConfig   cfg  = get_config();

        const NativeToolSpec *found = nullptr;
        for (const auto &t : native_tool_catalog()) {
            if (t.name == name) { found = &t; break; }
        }
        if (!found) {
            return make_error(id, -32602, "Unknown tool: " + name).dump();
        }
        if (!group_enabled(cfg, found->group)) {
            return json{
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", {{"content", json::array({{{"type", "text"}, {"text", "Error: Tool group '" + found->group + "' is disabled in Bambu Studio Preferences -> MCP."}}})}, {"isError", true}}}
            }.dump();
        }
        if (found->name == "plate_print" && !args.contains("action")) {
            args["action"] = "dialog";
        }
        try {
            json res = dispatch_method(found->rpc_method, args, m_pipe_name);
            if (res.is_object() && res.contains("__rpc_error__")) {
                std::string msg = res["__rpc_error__"].value("message", "Studio error");
                return json{
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", {{"content", json::array({{{"type", "text"}, {"text", "Error: " + msg}}})}, {"isError", true}}}
                }.dump();
            }
            return json{
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", {{"content", json::array({{{"type", "text"}, {"text", res.dump(2)}}})}}}
            }.dump();
        } catch (const std::exception &ex) {
            return json{
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", {{"content", json::array({{{"type", "text"}, {"text", std::string("Error: ") + ex.what()}}})}, {"isError", true}}}
            }.dump();
        }
    }
    if (method == "resources/list") {
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"resources", json::array()}}}}.dump();
    }
    if (method == "prompts/list") {
        return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"prompts", json::array()}}}}.dump();
    }
    return make_error(id, -32601, "Method not found: " + method).dump();
}

void McpRpcServer::http_loop()
{
    namespace beast = boost::beast;
    namespace http  = beast::http;
    using tcp       = boost::asio::ip::tcp;

    int port = get_config().http_port;
    try {
        boost::asio::io_context ioc{1};
        tcp::acceptor acceptor{ioc};
        tcp::endpoint ep{boost::asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(port)};
        acceptor.open(ep.protocol());
        acceptor.set_option(boost::asio::socket_base::reuse_address(true));
        acceptor.bind(ep);
        acceptor.listen();
        acceptor.non_blocking(true);

        auto handle_connection = [this](tcp::socket socket) {
            struct WorkerGuard {
                std::atomic<int> &counter;
                explicit WorkerGuard(std::atomic<int> &c) : counter(c) {}
                ~WorkerGuard() { counter.fetch_sub(1); }
            } guard(m_active_http_workers);

            try {
                // Enforce socket read/write timeouts so stalled clients cannot leak worker threads.
#ifdef _WIN32
                DWORD rcv_to = 30000;
                DWORD snd_to = 30000;
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&rcv_to), sizeof(rcv_to));
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&snd_to), sizeof(snd_to));
#else
                struct timeval tv{30, 0};
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
                beast::flat_buffer buffer;
                http::request_parser<http::string_body> parser;
                parser.body_limit(16 * 1024 * 1024);
                http::read(socket, buffer, parser);
                http::request<http::string_body> req = parser.release();

                http::response<http::string_body> res{http::status::ok, req.version()};
                res.set(http::field::server, "BambuStudio-MCP");
                res.set(http::field::content_type, "application/json; charset=utf-8");
                res.set(http::field::access_control_allow_origin, "*");
                res.set(http::field::access_control_allow_methods, "GET, POST, DELETE, OPTIONS");
                res.set(http::field::access_control_allow_headers, "Content-Type, Accept, Mcp-Session-Id, Mcp-Protocol-Version");
                res.keep_alive(false);

                if (req.method() == http::verb::options) {
                    res.result(http::status::no_content);
                } else if (req.method() == http::verb::get && req.target() == "/health") {
                    McpConfig cfg = get_config();
                    res.body() = json{
                        {"ok", true},
                        {"version", SLIC3R_VERSION},
                        {"endpoint", endpoint_url()},
                        {"port", cfg.http_port},
                        {"pipe", m_pipe_name},
                        {"toolsRevision", m_tools_revision.load()},
                        {"enabledTools", enabled_tool_count()},
                        {"groups", cfg.groups}
                    }.dump(2);
                } else if (req.method() == http::verb::post && (req.target() == "/mcp" || req.target() == "/")) {
                    std::string out = handle_mcp_request(req.body());
                    if (out.empty()) {
                        res.result(http::status::accepted);
                    } else {
                        res.body() = out;
                    }
                } else if (req.method() == http::verb::delete_ && (req.target() == "/mcp" || req.target() == "/")) {
                    res.result(http::status::no_content);
                } else if (req.method() == http::verb::get && (req.target() == "/mcp" || req.target() == "/")) {
                    res.result(http::status::method_not_allowed);
                    res.set(http::field::allow, "POST, DELETE, OPTIONS");
                    res.body() = json{{"error", "Use POST /mcp for JSON-RPC requests"}}.dump();
                } else {
                    res.result(http::status::not_found);
                    res.body() = json{{"error", "Use POST /mcp or GET /health"}}.dump();
                }

                res.prepare_payload();
                http::write(socket, res);
                boost::system::error_code sec;
                socket.shutdown(tcp::socket::shutdown_send, sec);
            } catch (const std::exception &ex) {
                BOOST_LOG_TRIVIAL(warning) << "McpRpcServer HTTP request error: " << ex.what();
            }
        };

        while (m_running.load()) {
            tcp::socket socket{ioc};
            boost::system::error_code ec;
            acceptor.accept(socket, ec);
            if (ec == boost::asio::error::would_block || ec == boost::asio::error::try_again) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            if (ec) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }

            if (m_active_http_workers.load() >= 16) {
                // Under heavy concurrency, serve inline to apply natural backpressure.
                m_active_http_workers.fetch_add(1);
                handle_connection(std::move(socket));
            } else {
                m_active_http_workers.fetch_add(1);
                std::thread(handle_connection, std::move(socket)).detach();
            }
        }
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "McpRpcServer HTTP server failed on port " << port << ": " << ex.what();
    }
}

void McpRpcServer::pipe_loop()
{
#ifdef _WIN32
    std::wstring wpipe(m_pipe_name.begin(), m_pipe_name.end());
    HANDLE       stop_ev = static_cast<HANDLE>(m_stop_event);

    while (m_running.load()) {
        HANDLE pipe = CreateNamedPipeW(
            wpipe.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            65536,
            65536,
            0,
            nullptr);

        if (pipe == INVALID_HANDLE_VALUE) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        if (!connected) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                HANDLE waits[2] = {ov.hEvent, stop_ev};
                DWORD  w        = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (w != WAIT_OBJECT_0) {
                    CancelIo(pipe);
                    CloseHandle(ov.hEvent);
                    CloseHandle(pipe);
                    break;
                }
                DWORD transferred = 0;
                connected = GetOverlappedResult(pipe, &ov, &transferred, FALSE);
            } else if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            }
        }
        CloseHandle(ov.hEvent);

        if (!connected || !m_running.load()) {
            CloseHandle(pipe);
            continue;
        }

        std::string buffer;
        char        chunk[4096];
        while (m_running.load()) {
            OVERLAPPED rov{};
            rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            DWORD bytes_read = 0;
            BOOL  ok         = ReadFile(pipe, chunk, sizeof(chunk), &bytes_read, &rov);
            if (!ok) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE waits[2] = {rov.hEvent, stop_ev};
                    DWORD  w        = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    if (w != WAIT_OBJECT_0) {
                        CancelIo(pipe);
                        CloseHandle(rov.hEvent);
                        break;
                    }
                    ok = GetOverlappedResult(pipe, &rov, &bytes_read, FALSE);
                }
            }
            CloseHandle(rov.hEvent);
            if (!ok || bytes_read == 0) break;

            buffer.append(chunk, bytes_read);
            size_t nl = std::string::npos;
            while ((nl = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, nl);
                buffer.erase(0, nl + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line.empty()) continue;

                std::string reply = handle_rpc_line(line);
                OVERLAPPED  wov{};
                wov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                DWORD written = 0;
                BOOL  wok     = WriteFile(pipe, reply.data(), static_cast<DWORD>(reply.size()), &written, &wov);
                if (!wok && GetLastError() == ERROR_IO_PENDING) {
                    GetOverlappedResult(pipe, &wov, &written, TRUE);
                }
                CloseHandle(wov.hEvent);
            }
        }

        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
#endif
}

} // namespace GUI
} // namespace Slic3r
