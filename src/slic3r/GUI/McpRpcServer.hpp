#ifndef slic3r_McpRpcServer_hpp_
#define slic3r_McpRpcServer_hpp_

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace Slic3r {
namespace GUI {

struct McpConfig
{
    bool auto_start = true;
    int  http_port  = 28765;
    std::map<std::string, bool> groups = {
        {"studio",  true},
        {"project", true},
        {"scene",   true},
        {"preset",  true},
        {"slice",   true},
        {"calib",   true},
        {"device",  true},
    };
};

/**
 * Embedded Bambu Studio MCP Server (Blender-MCP style, native inside Studio):
 *   1. Standard MCP Streamable HTTP endpoint: http://127.0.0.1:<port>/mcp
 *   2. Windows Named Pipe JSON-RPC 2.0 endpoint: \\.\pipe\bambu-studio-mcp
 * All Plater/PresetBundle/MainFrame/DeviceManager calls are marshaled onto
 * the wxWidgets main UI thread via wxGetApp().CallAfter().
 */
class McpRpcServer
{
public:
    static McpRpcServer &instance();
    static bool          is_headless_rpc_active();
    static void          set_headless_rpc_active(bool active);

    void start_if_enabled();
    void start();
    void stop();
    void restart();
    void refresh_tools();

    bool        is_running() const { return m_running.load(); }
    std::string pipe_name() const { return m_pipe_name; }
    std::string endpoint_url() const;
    int         tools_revision() const { return m_tools_revision.load(); }
    size_t      enabled_tool_count() const;

    McpConfig get_config() const;
    void      set_config(const McpConfig &cfg);

private:
    McpRpcServer();
    ~McpRpcServer();
    McpRpcServer(const McpRpcServer &) = delete;
    McpRpcServer &operator=(const McpRpcServer &) = delete;

    void        load_config();
    void        save_config_locked() const;
    std::string config_file_path() const;

    void        pipe_loop();
    void        http_loop();
    std::string handle_rpc_line(const std::string &line);
    std::string handle_mcp_request(const std::string &body);

    mutable std::mutex m_cfg_mutex;
    McpConfig          m_config;

    std::atomic<bool> m_running{false};
    std::atomic<int>  m_tools_revision{1};
    std::atomic<int>  m_active_http_workers{0};
    std::string       m_pipe_name;
    std::thread       m_pipe_thread;
    std::thread       m_http_thread;
#ifdef _WIN32
    void *m_stop_event{nullptr};
#endif
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_McpRpcServer_hpp_
