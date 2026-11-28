#include "AnycubicLink.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/filesystem.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/beast/core/detail/base64.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/asio.hpp>
#include <boost/process.hpp>
#ifdef _WIN32
#include <boost/process/windows.hpp>
#endif
#include <nlohmann/json.hpp>

#include <openssl/md5.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/pem.h>

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"
#include "Http.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include <miniz.h>

namespace fs = boost::filesystem;
namespace net = boost::asio;
using tcp = boost::asio::ip::tcp;
using json = nlohmann::json;

namespace Slic3r {

namespace {

std::mutex g_anycubic_bridge_mutex;
std::unique_ptr<boost::process::child> g_anycubic_bridge_process;
std::string g_anycubic_bridge_host;
std::string g_anycubic_bridge_token;

// Restarts the bridge when its process ends while a printer is configured: the
// camera, notifications and MCP all go through it, and nothing else starts it
// again until the printer preset changes.
constexpr auto          ANYCUBIC_BRIDGE_WATCH_INTERVAL = std::chrono::seconds(5);
std::mutex              g_anycubic_watchdog_mutex;
std::condition_variable g_anycubic_watchdog_cv;
std::thread             g_anycubic_watchdog;
bool                    g_anycubic_watchdog_stop = false;

fs::path anycubic_bridge_token_path()
{
    return fs::path(data_dir()) / "anycubic-bridge.token";
}

std::string read_anycubic_bridge_token()
{
    std::ifstream stream(anycubic_bridge_token_path().string(), std::ios::binary);
    std::string token;
    std::getline(stream, token);
    boost::trim(token);
    return token;
}

std::string create_anycubic_bridge_token()
{
    const std::string token = boost::uuids::to_string(boost::uuids::random_generator()());
    std::ofstream stream(anycubic_bridge_token_path().string(), std::ios::binary | std::ios::trunc);
    stream << token;
    return stream ? token : std::string();
}

bool local_anycubic_bridge_matches(const std::string& host)
{
    bool matches = false;
    try {
        auto request = Http::get("http://127.0.0.1:18988/health");
        request.timeout_connect(1)
            .timeout_max(2)
            .on_complete([&](std::string body, unsigned status) {
                if (status != 200)
                    return;
                const auto payload = json::parse(body, nullptr, false, true);
                matches = !payload.is_discarded() && payload.value("ip", "") == host;
            })
            .perform_sync();
    } catch (...) {}
    return matches;
}

bool local_anycubic_bridge_running()
{
    bool running = false;
    try {
        auto request = Http::get("http://127.0.0.1:18988/health");
        request.timeout_connect(1)
            .timeout_max(2)
            .on_complete([&](std::string, unsigned status) { running = status == 200; })
            .perform_sync();
    } catch (...) {}
    return running;
}

bool ensure_anycubic_bridge(const std::string& host)
{
    if (host.empty())
        return false;

    std::lock_guard<std::mutex> lock(g_anycubic_bridge_mutex);
    if (g_anycubic_bridge_process && g_anycubic_bridge_process->running() && g_anycubic_bridge_host == host)
        return true;
    if (local_anycubic_bridge_matches(host)) {
        // A compatible bridge may have been started by another OrcaCubic process.
        // It is intentionally not adopted or terminated by this process.
        g_anycubic_bridge_token = read_anycubic_bridge_token();
        g_anycubic_bridge_host = host;
        return !g_anycubic_bridge_token.empty();
    }

    // Retarget a bridge owned by this process before treating the shared port as
    // an incompatible bridge owned by another OrcaCubic process.
    if (g_anycubic_bridge_process && g_anycubic_bridge_process->running()) {
        try {
            auto request = Http::post("http://127.0.0.1:18988/shutdown");
            request.header("X-OrcaCubic-Token", g_anycubic_bridge_token)
                .set_post_body(std::string("{}"))
                .timeout_connect(1)
                .timeout_max(2)
                .perform_sync();
        } catch (...) {}
        for (int attempt = 0; attempt < 20 && g_anycubic_bridge_process->running(); ++attempt)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (g_anycubic_bridge_process->running())
            g_anycubic_bridge_process->terminate();
        g_anycubic_bridge_process->wait();
        g_anycubic_bridge_process.reset();
        g_anycubic_bridge_host.clear();
        g_anycubic_bridge_token.clear();
    }

    if (local_anycubic_bridge_running()) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] Local bridge port 18988 is owned by a bridge configured for another printer";
        return false;
    }

    const fs::path script = fs::path(resources_dir()) / "scripts" / "anycubic_lan_daemon.py";
    const std::string python = PythonInterpreter::bundled_python_executable();
    if (python.empty() || !fs::exists(script)) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] Bundled LAN bridge runtime is unavailable";
        return false;
    }

    g_anycubic_bridge_token = create_anycubic_bridge_token();
    if (g_anycubic_bridge_token.empty()) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] Could not create the local bridge authentication token";
        return false;
    }

    // The bridge's output goes to a log beside OrcaMartelo's own; the previous run's is kept.
    const fs::path log_dir = fs::path(data_dir()) / "log";
    const fs::path log     = log_dir / "anycubic_bridge.log";
    try {
        fs::create_directories(log_dir);
        if (fs::exists(log))
            fs::rename(log, log_dir / "anycubic_bridge.prev.log");
    } catch (const std::exception &) {}

    try {
        // -I: isolated from the PYTHON* variables and user packages of other Python
        // installations, which could load the wrong libraries into the bundled runtime.
        // -u and -X utf8: an unbuffered log that any file or printer name can be written to.
        g_anycubic_bridge_process = std::make_unique<boost::process::child>(
            python,
            "-I",
            "-u",
            "-X",
            "utf8",
            script.string(),
            host,
            g_anycubic_bridge_token,
            boost::process::start_dir(script.parent_path().string()),
            // Where the bridge keeps the camera snapshots it takes for MCP clients.
            boost::process::env["ORCAMARTELO_DATA_DIR"] = data_dir(),
#ifdef _WIN32
            boost::process::windows::create_no_window,
#endif
            (boost::process::std_out & boost::process::std_err) > log.string(),
            boost::process::std_in < boost::process::null);
        g_anycubic_bridge_host = host;
        BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Started bundled LAN bridge for configured printer host";
        return true;
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] Failed to start bundled LAN bridge: " << error.what();
        g_anycubic_bridge_process.reset();
        g_anycubic_bridge_host.clear();
        g_anycubic_bridge_token.clear();
        return false;
    }
}

void revive_anycubic_bridge()
{
    std::string host;
    {
        std::lock_guard<std::mutex> lock(g_anycubic_bridge_mutex);
        if (g_anycubic_bridge_host.empty())
            return;
        if (g_anycubic_bridge_process) {
            if (g_anycubic_bridge_process->running())
                return;
            g_anycubic_bridge_process->wait(); // Reap it before starting another.
            g_anycubic_bridge_process.reset();
        }
        host = g_anycubic_bridge_host;
    }
    // A bridge of another OrcaMartelo window for the same printer serves this one too.
    if (local_anycubic_bridge_matches(host))
        return;
    BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] The LAN bridge stopped; starting it again";
    ensure_anycubic_bridge(host);
}

void start_anycubic_bridge_watchdog()
{
    std::lock_guard<std::mutex> lock(g_anycubic_watchdog_mutex);
    if (g_anycubic_watchdog.joinable())
        return;
    g_anycubic_watchdog_stop = false;
    g_anycubic_watchdog      = std::thread([]() {
        std::unique_lock<std::mutex> lock(g_anycubic_watchdog_mutex);
        while (!g_anycubic_watchdog_cv.wait_for(lock, ANYCUBIC_BRIDGE_WATCH_INTERVAL, [] { return g_anycubic_watchdog_stop; })) {
            lock.unlock();
            try {
                revive_anycubic_bridge();
            } catch (const std::exception &error) {
                BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] Could not restart the LAN bridge: " << error.what();
            }
            lock.lock();
        }
    });
}

void stop_anycubic_bridge_watchdog()
{
    {
        std::lock_guard<std::mutex> lock(g_anycubic_watchdog_mutex);
        g_anycubic_watchdog_stop = true;
    }
    g_anycubic_watchdog_cv.notify_all();
    // Joined without the bridge lock: the watchdog may be waiting for it in ensure_anycubic_bridge().
    if (g_anycubic_watchdog.joinable() && g_anycubic_watchdog.get_id() != std::this_thread::get_id())
        g_anycubic_watchdog.join();
}

} // namespace

std::string normalize_anycubic_material(std::string material)
{
    boost::to_upper(material);
    boost::trim(material);
    const std::vector<std::string> prefixes = {"GENERIC", "ANYCUBIC", "ESUN", "SUNLU", "BAMBU", "POLYMAKER", "OVERTURE", "ELEGOO"};
    for (const auto& prefix : prefixes) {
        if (boost::starts_with(material, prefix)) {
            material.erase(0, prefix.size());
            boost::trim(material);
            break;
        }
    }
    material.erase(std::remove_if(material.begin(), material.end(), [](unsigned char ch) { return !std::isalnum(ch); }), material.end());
    // A Shore hardness ("TPU 95A") names a grade, not a material: the profiles call it "TPU".
    const size_t n = material.size();
    if (n >= 4 && (material[n - 1] == 'A' || material[n - 1] == 'D') && std::isdigit((unsigned char) material[n - 2]) &&
        std::isdigit((unsigned char) material[n - 3]) && !std::isdigit((unsigned char) material[n - 4]))
        material.erase(n - 3);
    return material;
}

namespace {
std::string md5_hex(const std::string& input)
{
    unsigned char digest[MD5_DIGEST_LENGTH];
    MD5(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest);
    char hex[33];
    for (int i = 0; i < 16; ++i) {
        snprintf(&hex[i * 2], 3, "%02x", digest[i]);
    }
    hex[32] = '\0';
    return std::string(hex);
}
} // namespace

static bool is_tool_command(const std::string& line, std::string& tool_out)
{
    size_t start = line.find_first_not_of(" \t\r");
    if (start == std::string::npos || line[start] != 'T')
        return false;
    size_t num_start = start + 1;
    size_t num_end = num_start;
    while (num_end < line.size() && isdigit(static_cast<unsigned char>(line[num_end])))
        ++num_end;
    if (num_end == num_start)
        return false;
    if (num_end < line.size()) {
        char next = line[num_end];
        if (next != ' ' && next != '\t' && next != '\r' && next != '\n' && next != ';')
            return false;
    }
    tool_out = line.substr(start, num_end - start);
    return true;
}

bool skip_first_toolchange_in_gcode(const std::string& input, std::string& output, const std::string& custom_script)
{
    std::istringstream stream(input);
    std::ostringstream out;
    std::string line;
    std::vector<std::string> flush_block;
    bool replaced = false;
    bool in_flush_block = false;
    std::string found_tool;

    auto emit_replacement = [&out, &custom_script](const std::string& tool_name) {
        out << "; [OrcaCubic] Replace first tool change (" << tool_name << ") with initial purge at purge box\n";
        if (custom_script.empty()) {
            out << "M83\n";
            out << "G28 X\n";
            out << "G1 E40 F300\n";
            out << "M106 S229\n";
            out << "M400 P2000\n";
            out << "G1 X20 F15000\n";
            out << "G28 X\n";
        } else {
            out << custom_script;
            if (!custom_script.empty() && custom_script.back() != '\n')
                out << "\n";
        }
    };

    while (std::getline(stream, line)) {
        if (!replaced) {
            if (!in_flush_block) {
                if (line.find("; FLUSH_START") != std::string::npos || line.find(";FLUSH_START") != std::string::npos) {
                    in_flush_block = true;
                    flush_block.clear();
                    flush_block.push_back(line);
                    found_tool.clear();
                    continue;
                }
                std::string tool;
                if (is_tool_command(line, tool)) {
                    replaced = true;
                    emit_replacement(tool);
                    continue;
                }
            } else {
                flush_block.push_back(line);
                std::string tool;
                if (is_tool_command(line, tool)) {
                    found_tool = tool;
                }
                if (line.find("; FLUSH_END") != std::string::npos || line.find(";FLUSH_END") != std::string::npos) {
                    in_flush_block = false;
                    if (!found_tool.empty()) {
                        replaced = true;
                        emit_replacement(found_tool);
                        flush_block.clear();
                        continue;
                    } else {
                        for (const std::string& buffered_line : flush_block)
                            out << buffered_line << "\n";
                        flush_block.clear();
                        continue;
                    }
                }
                continue;
            }
        }
        out << line << "\n";
    }

    if (in_flush_block && !replaced) {
        for (const std::string& buffered_line : flush_block)
            out << buffered_line << "\n";
    }

    output = out.str();
    return replaced;
}

bool process_gcode_to_skip_first_toolchange(const boost::filesystem::path& src_path, boost::filesystem::path& dst_path, std::string& err, const std::string& custom_script)
{
    boost::system::error_code ec;
    if (!fs::exists(src_path, ec)) {
        err = "Source file does not exist";
        return false;
    }

    std::string ext = src_path.extension().string();
    boost::to_lower(ext);

    bool is_zip = (ext == ".3mf");
    if (!is_zip) {
        std::ifstream test_in(src_path.string(), std::ios::binary);
        if (test_in) {
            char magic[4] = {0};
            test_in.read(magic, 4);
            if (test_in.gcount() == 4 && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 0x03 && magic[3] == 0x04) {
                is_zip = true;
            }
        }
    }

    fs::path temp_dir = boost::filesystem::temp_directory_path(ec);
    if (ec)
        temp_dir = fs::path(getenv("TEMP") ? getenv("TEMP") : ".");
    std::string temp_name = (boost::format("orcacubic_pre_engage_%1%%2%")
        % std::chrono::steady_clock::now().time_since_epoch().count() % (is_zip ? ".3mf" : ".gcode")).str();
    dst_path = temp_dir / temp_name;

    if (is_zip) {
        mz_zip_archive reader;
        mz_zip_zero_struct(&reader);
        if (!mz_zip_reader_init_file(&reader, src_path.string().c_str(), 0)) {
            err = "Failed to open 3MF zip archive for reading";
            return false;
        }

        mz_zip_archive writer;
        mz_zip_zero_struct(&writer);
        if (!mz_zip_writer_init_file(&writer, dst_path.string().c_str(), 0)) {
            mz_zip_reader_end(&reader);
            err = "Failed to create temporary 3MF zip archive";
            return false;
        }

        const mz_uint num_files = mz_zip_reader_get_num_files(&reader);
        constexpr mz_uint64 max_gcode_entry_size = 512ull * 1024ull * 1024ull;
        bool any_replaced = false;
        bool writer_ok = true;

        std::map<std::string, std::string> modified_gcodes;
        std::map<std::string, std::string> modified_md5s;

        for (mz_uint i = 0; i < num_files; ++i) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&reader, i, &stat))
                continue;

            std::string entry_name = stat.m_filename;
            if (boost::ends_with(entry_name, ".gcode")) {
                if (stat.m_uncomp_size > max_gcode_entry_size) {
                    mz_zip_writer_end(&writer);
                    mz_zip_reader_end(&reader);
                    fs::remove(dst_path, ec);
                    err = "3MF G-code entry is too large to post-process safely";
                    return false;
                }
                size_t uncomp_size = 0;
                void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
                if (data) {
                    std::string gcode_text(static_cast<const char*>(data), uncomp_size);
                    free(data);

                    std::string modified_text;
                    if (skip_first_toolchange_in_gcode(gcode_text, modified_text, custom_script)) {
                        any_replaced = true;
                        std::string new_md5 = boost::to_upper_copy(md5_hex(modified_text));
                        modified_md5s[entry_name + ".md5"] = std::move(new_md5);
                        modified_gcodes[entry_name] = std::move(modified_text);
                    }
                }
            }
        }

        for (mz_uint i = 0; i < num_files; ++i) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&reader, i, &stat))
                continue;

            std::string entry_name = stat.m_filename;
            auto it_gcode = modified_gcodes.find(entry_name);
            if (it_gcode != modified_gcodes.end()) {
                writer_ok = mz_zip_writer_add_mem(&writer, entry_name.c_str(), it_gcode->second.data(), it_gcode->second.size(), MZ_DEFAULT_COMPRESSION) != 0;
            } else {
                auto it_md5 = modified_md5s.find(entry_name);
                if (it_md5 != modified_md5s.end()) {
                    writer_ok = mz_zip_writer_add_mem(&writer, entry_name.c_str(), it_md5->second.data(), it_md5->second.size(), MZ_DEFAULT_COMPRESSION) != 0;
                } else {
                    writer_ok = mz_zip_writer_add_from_zip_reader(&writer, &reader, i) != 0;
                }
            }
            if (!writer_ok)
                break;
        }

        const bool finalized = writer_ok && mz_zip_writer_finalize_archive(&writer) != 0;
        mz_zip_writer_end(&writer);
        mz_zip_reader_end(&reader);

        if (!finalized) {
            fs::remove(dst_path, ec);
            err = "Failed to create a complete post-processed 3MF archive";
            return false;
        }
        if (!any_replaced) {
            fs::remove(dst_path, ec);
            err = "No toolchange found in 3MF archive";
            return false;
        }
        return true;
    } else {
        std::ifstream in(src_path.string(), std::ios::binary | std::ios::ate);
        if (!in) {
            err = "Failed to open G-code file for reading";
            return false;
        }
        constexpr std::streamoff max_gcode_file_size = 512ll * 1024ll * 1024ll;
        const std::streamoff file_size = in.tellg();
        if (file_size < 0 || file_size > max_gcode_file_size) {
            err = "G-code file is too large to post-process safely";
            return false;
        }
        in.seekg(0, std::ios::beg);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();

        std::string modified;
        if (!skip_first_toolchange_in_gcode(content, modified, custom_script)) {
            err = "No initial toolchange found in G-code";
            return false;
        }

        std::ofstream out(dst_path.string(), std::ios::binary);
        if (!out) {
            err = "Failed to write temporary G-code file";
            return false;
        }
        out.write(modified.data(), modified.size());
        out.close();
        return true;
    }
}

// Value of a "; key = value" line of the G-code (the last occurrence, as the config block is near the end).
static std::string anycubic_gcode_value(const std::string& gcode, const std::string& key)
{
    const std::string tag = "\n; " + key + " = ";
    const size_t pos = gcode.rfind(tag);
    if (pos == std::string::npos)
        return {};
    const size_t begin = pos + tag.size();
    std::string value = gcode.substr(begin, gcode.find_first_of("\r\n", begin) - begin);
    boost::trim(value);
    return value;
}

// Make the G-code carry the metadata Anycubic Slicer Next writes: the printer's own software reads it
// to show the job (layers, time) and to prepare the print, and ignores the slicer's generic keys:
// - the "generated by AnycubicSlicerNext" signature;
// - its header lines (exclude_object, model_instances, source_info, paint_info, project_info...), with paint_info
//   (material and color of each tool) also in an ams_info block at the end;
// - the config block wrapped as "CONFIG_BLOCK_START = begin / AnycubicSlicer_config", ending with
//   first_layer_temperature, first_layer_bed_temperature and bed_temperature;
// - a statistics block at the end.
static bool ensure_anycubic_gcode_header_in_text(std::string& gcode)
{
    bool modified = false;
    if (gcode.find("generated by Anycubic") == std::string::npos) {
        const std::string signature = "; generated by AnycubicSlicerNext\n";
        auto pos = gcode.find("; HEADER_BLOCK_START\n");
        if (pos != std::string::npos) {
            gcode.insert(pos + std::string("; HEADER_BLOCK_START\n").length(), signature);
        } else {
            gcode.insert(0, signature);
        }
        modified = true;
    }

    // paint_info: the tools the plate uses ("; filament: 1,3", 1-based) with their type and color.
    std::string paint_info;
    {
        std::vector<std::string> types, colors, used;
        const std::string types_str = anycubic_gcode_value(gcode, "filament_type");
        const std::string colors_str = anycubic_gcode_value(gcode, "filament_colour");
        boost::split(types, types_str, boost::is_any_of(";"));
        boost::split(colors, colors_str, boost::is_any_of(";"));
        const size_t used_pos = gcode.find("\n; filament: ");
        if (used_pos != std::string::npos) {
            const size_t begin = used_pos + std::string("\n; filament: ").size();
            const std::string used_str = gcode.substr(begin, gcode.find_first_of("\r\n", begin) - begin);
            boost::split(used, used_str, boost::is_any_of(","));
        }
        json paints = json::array();
        for (const std::string& tool_str : used) {
            const int tool = std::atoi(tool_str.c_str()) - 1;
            if (tool < 0 || tool >= static_cast<int>(types.size()))
                continue;
            std::string hex = tool < static_cast<int>(colors.size()) ? colors[tool] : std::string();
            if (!hex.empty() && hex[0] == '#')
                hex.erase(0, 1);
            const unsigned long rgb = hex.size() >= 6 ? std::strtoul(hex.substr(0, 6).c_str(), nullptr, 16) : 0xFFFFFFul;
            paints.push_back({{"material_type", types[tool]},
                              {"paint_color", json::array({(rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF})},
                              {"paint_index", tool}});
        }
        if (!paints.empty())
            paint_info = "; paint_info = " + paints.dump() + "\n";
    }

    // Header lines of Anycubic Slicer Next. The printer only heats the bed for the auto leveling of a job
    // whose header has them, and OrcaSlicer's "; filament: 1,3" line is not among them.
    if (size_t header_end = gcode.find("; HEADER_BLOCK_END\n");
        header_end != std::string::npos && gcode.rfind("; source_info:", header_end) == std::string::npos) {
        for (const char* line : {"\n; filament: ", "\n; paint_info = "})
            if (const size_t pos = gcode.rfind(line, header_end); pos != std::string::npos) {
                const size_t eol = gcode.find('\n', pos + 1);
                gcode.erase(pos + 1, eol - pos);
                header_end = gcode.find("; HEADER_BLOCK_END\n");
            }

        json models = json::array();
        const std::string define = "\nEXCLUDE_OBJECT_DEFINE NAME=";
        for (size_t pos = gcode.find(define); pos != std::string::npos; pos = gcode.find(define, pos + 1)) {
            const size_t begin = pos + define.size();
            models.push_back({{"file_source", 0}, {"mo_file_id", -1}, {"name", gcode.substr(begin, gcode.find_first_of(" \r\n", begin) - begin)}});
        }
        const json source_info = {{"models", models}, {"models_from", 0}, {"plate_index", 1}, {"slice_paras_process", 1},
                                  {"software_version", "AnycubicSlicerNext 1.4.1.2 20260604104233"}};

        const auto numbers = [&gcode](const std::string& key) {
            std::vector<std::string> items;
            const std::string value = anycubic_gcode_value(gcode, key);
            if (!value.empty())
                boost::split(items, value, boost::is_any_of(","));
            json result = json::array();
            for (const std::string& item : items)
                result.push_back(std::atof(item.c_str()));
            return result;
        };
        const json matrix = numbers("flush_volumes_matrix");
        json channels = json::array();
        for (size_t i = 0, n = size_t(std::lround(std::sqrt(double(matrix.size())))); i < n; ++i)
            channels.push_back(1.0);
        const std::string multiplier = anycubic_gcode_value(gcode, "flush_multiplier");
        const json project_info = {{"flush_multiplier", multiplier.empty() ? 1.0 : std::atof(multiplier.c_str())},
                                   {"flush_volumes_chan_multipliers", channels},
                                   {"flush_volumes_matrix", matrix},
                                   {"flush_volumes_vector", numbers("flush_volumes_vector")}};

        std::string lines = "; exclude_object: " + std::string(models.empty() ? "0" : "1") + "\n" +
                            "; model_instances: " + std::to_string(std::max<size_t>(models.size(), 1)) + "\n" +
                            "; source_info: " + source_info.dump() + "\n" + paint_info +
                            "; project_info = " + project_info.dump() + "\n; flush_multiplier_calculate_by_acnext: 1\n; test_mode: 0\n";
        gcode.insert(header_end, lines);
        modified = true;
    }

    // The printer takes the bed temperature from the first line starting with "; bed_temperature", so
    // OrcaSlicer's "; bed_temperature_formula = by_highest_temp" made it read a word instead of a number:
    // it showed that word as the bed temperature, called the G-code incomplete and left the bed off.
    for (size_t pos; (pos = gcode.find("\n; bed_temperature_formula =")) != std::string::npos;) {
        const size_t eol = gcode.find('\n', pos + 1);
        gcode.erase(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        modified = true;
    }

    const std::string config_start = "; CONFIG_BLOCK_START\n";
    const std::string config_end   = "; CONFIG_BLOCK_END\n";
    if (const size_t pos = gcode.find(config_start); pos != std::string::npos) {
        gcode.replace(pos, config_start.size(), "; CONFIG_BLOCK_START = begin\n; AnycubicSlicer_config = begin\n");
        modified = true;
    }
    if (const size_t pos = gcode.find(config_end); pos != std::string::npos) {
        // The leveling is prepared for the first layer, so bed_temperature repeats its temperature.
        const std::string bed_temp = anycubic_gcode_value(gcode, "first_layer_bed_temperature");
        std::string tail;
        if (!bed_temp.empty() && anycubic_gcode_value(gcode, "bed_temperature").empty())
            tail += "; bed_temperature = " + bed_temp + "\n";
        tail += "; AnycubicSlicer_config = end\n; CONFIG_BLOCK_END = end\n";
        gcode.replace(pos, config_end.size(), tail);
        modified = true;
    }

    while (!gcode.empty() && (gcode.back() == '\n' || gcode.back() == '\r'))
        gcode.pop_back();
    gcode += "\n";
    if (!paint_info.empty() && gcode.find("; ams_info = begin") == std::string::npos) {
        gcode += "\n; ams_info = begin\n" + paint_info + "; ams_info = end\n";
        modified = true;
    }

    if (gcode.find("; statistics = begin") == std::string::npos) {
        int total_layers = 0;
        auto p = gcode.find("; total layer number:");
        if (p == std::string::npos) p = gcode.find("; total layers count =");
        if (p == std::string::npos) p = gcode.find("; total layer number =");
        if (p != std::string::npos) {
            auto colon = gcode.find_first_of(":= ", p + 18);
            while (colon < gcode.size() && (gcode[colon] == ':' || gcode[colon] == '=' || gcode[colon] == ' '))
                ++colon;
            if (colon < gcode.size() && isdigit(static_cast<unsigned char>(gcode[colon]))) {
                total_layers = std::atoi(&gcode[colon]);
            }
        }
        std::string print_time_str = anycubic_gcode_value(gcode, "estimated printing time (normal mode)");
        if (print_time_str.empty())
            print_time_str = anycubic_gcode_value(gcode, "model printing time");
        // "; filament used [mm] = 1583.12, 0.00" -> total in meters, as Anycubic Slicer Next reports it.
        double used_mm = 0.;
        {
            std::vector<std::string> lengths;
            const std::string lengths_str = anycubic_gcode_value(gcode, "filament used [mm]");
            boost::split(lengths, lengths_str, boost::is_any_of(","));
            for (const std::string& length : lengths)
                used_mm += std::atof(length.c_str());
        }

        if (total_layers > 0 || !print_time_str.empty()) {
            std::string stats_block = "\n; statistics = begin\n";
            if (used_mm > 0.)
                stats_block += (boost::format("; used_filament = %.2f\n") % (used_mm / 1000.)).str();
            if (!print_time_str.empty())
                stats_block += (boost::format("; print_time = %1%\n") % print_time_str).str();
            if (total_layers > 0)
                stats_block += (boost::format("; total_layers = %1%\n") % total_layers).str();
            stats_block += "; statistics = end\n";
            gcode += stats_block;
            modified = true;
        }
    }

    return modified;
}

// Anycubic Slicer Next adds the plate seen from above (Metadata/top_N.png, 512 x 512) to the G-code
// header as a second thumbnail tagged "top". The printer's screen calls a G-code without it
// incomplete when the file is chosen there.
static bool anycubic_add_top_thumbnail(std::string& gcode, const std::string& png)
{
    if (png.empty() || gcode.find("; thumbnail begin 512x512") != std::string::npos)
        return false;
    const std::string block_end = "; THUMBNAIL_BLOCK_END\n";
    const size_t      pos       = gcode.find(block_end);
    if (pos == std::string::npos)
        return false;
    std::string encoded(boost::beast::detail::base64::encoded_size(png.size()), '\0');
    encoded.resize(boost::beast::detail::base64::encode(encoded.data(), png.data(), png.size()));
    std::string block = "\n; THUMBNAIL_BLOCK_START\n; thumbnail begin 512x512 " + std::to_string(encoded.size()) + " top\n";
    for (size_t i = 0; i < encoded.size(); i += 78)
        block += "; " + encoded.substr(i, 78) + "\n";
    block += "; thumbnail end\n" + block_end;
    gcode.insert(pos + block_end.size(), block);
    return true;
}

// Anycubic Slicer Next ships Metadata/plate_1.gcode.metadata next to the plate G-code: the G-code up to the
// end of the start G-code (header, thumbnails, start sequence) followed by everything after
// EXECUTABLE_BLOCK_END (statistics and config). The printer reads the job settings from this short file.
static std::string anycubic_gcode_metadata(const std::string& gcode)
{
    size_t head_end = gcode.find("\n; EXECUTABLE_BLOCK_HEAD");
    if (head_end == std::string::npos) {
        // OrcaSlicer has no EXECUTABLE_BLOCK_HEAD: the start G-code ends with the extrusion mode line.
        const std::string mode_line = "\nM83 ; use relative distances for extrusion";
        head_end = gcode.find(mode_line);
        if (head_end != std::string::npos)
            head_end += mode_line.size();
        else
            head_end = gcode.find("\n;LAYER_CHANGE");
    }
    const std::string block_end = "; EXECUTABLE_BLOCK_END";
    size_t tail_begin = gcode.rfind(block_end);
    if (head_end == std::string::npos || tail_begin == std::string::npos || tail_begin < head_end)
        return {};
    tail_begin += block_end.size();
    while (tail_begin < gcode.size() && (gcode[tail_begin] == '\n' || gcode[tail_begin] == '\r'))
        ++tail_begin;
    return gcode.substr(0, head_end) + "\n\n\n" + gcode.substr(tail_begin);
}

// Anycubic firmware expects the first plate's G-code at Metadata/plate_1.gcode
// and the thumbnail at Metadata/plate_1.png (and/or Metadata/thumbnail.png).
// When the user prints a different plate (e.g. plate 4), the 3MF contains
// plate_4.gcode and plate_4.png instead. Rename/map them so the printer can find both.
// Also ensures the Anycubic signature and statistics block are present for layer reporting.
bool rename_plate_to_first_in_3mf(const boost::filesystem::path& src_path, boost::filesystem::path& dst_path, std::string& err)
{
    boost::system::error_code ec;
    if (!fs::exists(src_path, ec)) {
        err = "Source file does not exist";
        return false;
    }

    std::string ext = src_path.extension().string();
    boost::to_lower(ext);
    if (ext != ".3mf") {
        err = "Not a 3MF file";
        return false;
    }

    fs::path temp_dir = boost::filesystem::temp_directory_path(ec);
    if (ec)
        temp_dir = fs::path(getenv("TEMP") ? getenv("TEMP") : ".");
    std::string temp_name = (boost::format("orcacubic_plate_rename_%1%.3mf")
        % std::chrono::steady_clock::now().time_since_epoch().count()).str();
    dst_path = temp_dir / temp_name;

    mz_zip_archive reader;
    mz_zip_zero_struct(&reader);
    if (!mz_zip_reader_init_file(&reader, src_path.string().c_str(), 0)) {
        err = "Failed to open 3MF zip archive for reading";
        return false;
    }

    mz_zip_archive writer;
    mz_zip_zero_struct(&writer);
    if (!mz_zip_writer_init_file(&writer, dst_path.string().c_str(), 0)) {
        mz_zip_reader_end(&reader);
        err = "Failed to create temporary 3MF zip archive";
        return false;
    }

    const mz_uint num_files = mz_zip_reader_get_num_files(&reader);
    bool writer_ok = true;
    bool any_renamed = false;

    // First pass: find plate gcode, md5, and any corresponding thumbnails
    std::string plate_gcode_name;
    std::string plate_gcode_content;
    std::string plate_md5_content;
    std::string fallback_plate1_gcode_name;
    std::string fallback_plate1_gcode_content;
    std::string fallback_plate1_md5_content;
    std::string plate_png_name;
    std::string plate_png_content;
    std::string plate_small_png_name;
    std::string plate_top_png_name;
    std::string plate_top_png_content;
    std::string plate_small_png_content;
    bool has_thumbnail_png = false;

    for (mz_uint i = 0; i < num_files; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&reader, i, &stat))
            continue;

        std::string entry_name = stat.m_filename;
        if (entry_name == "Metadata/thumbnail.png") {
            has_thumbnail_png = true;
        }

        if (boost::starts_with(entry_name, "Metadata/plate_") && boost::ends_with(entry_name, ".gcode")) {
            if (entry_name != "Metadata/plate_1.gcode") {
                size_t uncomp_size = 0;
                void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
                if (data) {
                    plate_gcode_name = entry_name;
                    plate_gcode_content = std::string(static_cast<const char*>(data), uncomp_size);
                    free(data);
                }
            } else {
                size_t uncomp_size = 0;
                void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
                if (data) {
                    fallback_plate1_gcode_name = entry_name;
                    fallback_plate1_gcode_content = std::string(static_cast<const char*>(data), uncomp_size);
                    free(data);
                }
            }
        } else if (boost::starts_with(entry_name, "Metadata/plate_") && boost::ends_with(entry_name, ".gcode.md5")) {
            if (entry_name != "Metadata/plate_1.gcode.md5") {
                size_t uncomp_size = 0;
                void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
                if (data) {
                    plate_md5_content = std::string(static_cast<const char*>(data), uncomp_size);
                    free(data);
                }
            } else {
                size_t uncomp_size = 0;
                void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
                if (data) {
                    fallback_plate1_md5_content = std::string(static_cast<const char*>(data), uncomp_size);
                    free(data);
                }
            }
        }
    }

    if (plate_gcode_name.empty() && !fallback_plate1_gcode_name.empty()) {
        plate_gcode_name = fallback_plate1_gcode_name;
        plate_gcode_content = fallback_plate1_gcode_content;
        plate_md5_content = fallback_plate1_md5_content;
    }

    // Determine plate prefix for corresponding thumbnail
    if (!plate_gcode_name.empty() && boost::ends_with(plate_gcode_name, ".gcode")) {
        std::string plate_prefix = plate_gcode_name.substr(0, plate_gcode_name.length() - 6);
        plate_png_name = plate_prefix + ".png";
        plate_small_png_name = plate_prefix + "_small.png";
        plate_top_png_name = "Metadata/top_" + plate_prefix.substr(std::string("Metadata/plate_").size()) + ".png";
    }

    // Extract thumbnail images if available
    for (mz_uint i = 0; i < num_files; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&reader, i, &stat))
            continue;

        std::string entry_name = stat.m_filename;
        if (!plate_top_png_name.empty() && entry_name == plate_top_png_name) {
            size_t uncomp_size = 0;
            if (void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0); data) {
                plate_top_png_content = std::string(static_cast<const char*>(data), uncomp_size);
                free(data);
            }
        } else if (!plate_png_name.empty() && entry_name == plate_png_name) {
            size_t uncomp_size = 0;
            void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
            if (data) {
                plate_png_content = std::string(static_cast<const char*>(data), uncomp_size);
                free(data);
            }
        } else if (!plate_small_png_name.empty() && entry_name == plate_small_png_name) {
            size_t uncomp_size = 0;
            void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
            if (data) {
                plate_small_png_content = std::string(static_cast<const char*>(data), uncomp_size);
                free(data);
            }
        } else if (plate_png_content.empty() && boost::starts_with(entry_name, "Metadata/plate_") && boost::ends_with(entry_name, ".png")) {
            size_t uncomp_size = 0;
            void* data = mz_zip_reader_extract_file_to_heap(&reader, entry_name.c_str(), &uncomp_size, 0);
            if (data) {
                plate_png_content = std::string(static_cast<const char*>(data), uncomp_size);
                free(data);
            }
        }
    }

    bool gcode_modified = false;
    std::string plate_metadata_content;
    if (!plate_gcode_content.empty()) {
        gcode_modified = anycubic_add_top_thumbnail(plate_gcode_content, plate_top_png_content);
        gcode_modified = ensure_anycubic_gcode_header_in_text(plate_gcode_content) || gcode_modified;
        if (gcode_modified) {
            plate_md5_content = boost::to_upper_copy(md5_hex(plate_gcode_content));
        }
        plate_metadata_content = anycubic_gcode_metadata(plate_gcode_content);
    }

    // Second pass: write all files, renaming the plate and thumbnails if found
    for (mz_uint i = 0; i < num_files; ++i) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&reader, i, &stat))
            continue;

        std::string entry_name = stat.m_filename;
        if (entry_name == plate_gcode_name) {
            writer_ok = mz_zip_writer_add_mem(&writer, "Metadata/plate_1.gcode", plate_gcode_content.data(), plate_gcode_content.size(), MZ_DEFAULT_COMPRESSION) != 0;
            if (gcode_modified || plate_gcode_name != "Metadata/plate_1.gcode") any_renamed = true;
        } else if (entry_name == plate_gcode_name + ".md5") {
            writer_ok = mz_zip_writer_add_mem(&writer, "Metadata/plate_1.gcode.md5", plate_md5_content.data(), plate_md5_content.size(), MZ_DEFAULT_COMPRESSION) != 0;
        } else if (boost::ends_with(entry_name, ".gcode.metadata") && !plate_metadata_content.empty()) {
            // Replaced by the one written below, made from the final plate G-code.
            any_renamed = true;
        } else if (!plate_png_name.empty() && entry_name == plate_png_name) {
            writer_ok = mz_zip_writer_add_mem(&writer, "Metadata/plate_1.png", plate_png_content.data(), plate_png_content.size(), MZ_DEFAULT_COMPRESSION) != 0;
            if (plate_png_name != "Metadata/plate_1.png") any_renamed = true;
        } else if (!plate_small_png_name.empty() && entry_name == plate_small_png_name) {
            writer_ok = mz_zip_writer_add_mem(&writer, "Metadata/plate_1_small.png", plate_small_png_content.data(), plate_small_png_content.size(), MZ_DEFAULT_COMPRESSION) != 0;
        } else {
            writer_ok = mz_zip_writer_add_from_zip_reader(&writer, &reader, i) != 0;
        }
        if (!writer_ok)
            break;
    }

    if (writer_ok && !plate_metadata_content.empty()) {
        writer_ok = mz_zip_writer_add_mem(&writer, "Metadata/plate_1.gcode.metadata", plate_metadata_content.data(), plate_metadata_content.size(), MZ_DEFAULT_COMPRESSION) != 0;
        any_renamed = true;
    }

    // Ensure Metadata/thumbnail.png is present in 3MF archive
    if (writer_ok && !plate_png_content.empty() && !has_thumbnail_png) {
        writer_ok = mz_zip_writer_add_mem(&writer, "Metadata/thumbnail.png", plate_png_content.data(), plate_png_content.size(), MZ_DEFAULT_COMPRESSION) != 0;
        any_renamed = true;
    }

    const bool finalized = writer_ok && mz_zip_writer_finalize_archive(&writer) != 0;
    mz_zip_writer_end(&writer);
    mz_zip_reader_end(&reader);

    if (!finalized) {
        fs::remove(dst_path, ec);
        err = "Failed to create a complete 3MF archive";
        return false;
    }
    if (!any_renamed) {
        fs::remove(dst_path, ec);
        err = "No modifications needed in 3MF archive";
        return false;
    }
    return true;
}

std::vector<AnycubicAmsMappingEntry> build_anycubic_ams_mapping(
    const std::vector<AnycubicToolFilament>& tools,
    const std::vector<AnycubicMaterialSlot>& slots,
    const std::vector<int>& selected_slot_ids)
{
    if (tools.empty() || selected_slot_ids.size() != tools.size())
        return {};

    std::vector<AnycubicAmsMappingEntry> result;
    result.reserve(tools.size());
    for (size_t index = 0; index < tools.size(); ++index) {
        const auto slot_it = std::find_if(slots.begin(), slots.end(), [&](const AnycubicMaterialSlot& slot) {
            return slot.slot_id == selected_slot_ids[index];
        });
        if (slot_it == slots.end() || !slot_it->loaded || slot_it->slot_id < 0 ||
            slot_it->source == "external" || slot_it->source == "external_mcb")
            return {};

        if (normalize_anycubic_material(slot_it->type) != normalize_anycubic_material(tools[index].type))
            return {};

        result.push_back({slot_it->slot_id, tools[index].tool_id, slot_it->type, slot_it->color, tools[index].color});
    }
    return result;
}

AnycubicTaskSettings build_anycubic_task_settings(const AnycubicPrintSettings& settings)
{
    return {
        settings.auto_leveling ? 1 : 0,
        settings.vibration_compensation ? 1 : 0,
        settings.flow_calibration ? 1 : 0,
        settings.timelapse ? 1 : 0
    };
}

std::vector<AnycubicPrinterCandidate> anycubic_printer_candidates()
{
    std::vector<AnycubicPrinterCandidate> candidates;
    if (GUI::wxGetApp().preset_bundle == nullptr)
        return candidates;

    const PresetCollection& printers = GUI::wxGetApp().preset_bundle->printers;
    const std::string selected_name = printers.get_edited_preset().name;
    for (const Preset& preset : printers.get_presets()) {
        const auto* host_type = preset.config.option<ConfigOptionEnum<PrintHostType>>("host_type");
        const auto* host = preset.config.option<ConfigOptionString>("print_host");
        if (host_type == nullptr || host == nullptr)
            continue;

        const auto* model = preset.config.option<ConfigOptionString>("printer_model");
        candidates.push_back({preset.name,
                              model == nullptr ? std::string{} : model->value,
                              host_type->value == htAnycubic ? "anycubic" : "other",
                              host->value,
                              preset.name == selected_name});
    }
    return candidates;
}

std::vector<AnycubicPrinterListEntry> build_anycubic_printer_list(
    const std::vector<AnycubicPrinterCandidate>& candidates,
    const std::string& active_host,
    const std::string& monitored_host)
{
    const auto normalize_host = [](std::string host) {
        boost::trim(host);
        if (boost::starts_with(host, "http://"))
            host.erase(0, 7);
        else if (boost::starts_with(host, "https://"))
            host.erase(0, 8);
        while (!host.empty() && host.back() == '/')
            host.pop_back();
        return host;
    };
    const std::string normalized_active_host = normalize_host(active_host);
    const std::string normalized_monitored_host = normalize_host(monitored_host);

    std::vector<AnycubicPrinterListEntry> result;
    for (const AnycubicPrinterCandidate& candidate : candidates) {
        if (candidate.host_type != "anycubic" || candidate.host.empty())
            continue;

        const std::string host = normalize_host(candidate.host);
        if (host.empty())
            continue;

        const bool active = host == normalized_active_host || (normalized_active_host.empty() && candidate.selected);
        const bool monitored = normalized_monitored_host.empty() ? active : host == normalized_monitored_host;
        result.push_back({candidate.preset_name, candidate.model_name, host, active, monitored, candidate.selected});
    }
    return result;
}

int find_anycubic_printer_candidate(
    const std::vector<AnycubicPrinterCandidate>& candidates,
    const std::string& preset_name)
{
    for (size_t index = 0; index < candidates.size(); ++index)
        if (candidates[index].preset_name == preset_name &&
            candidates[index].host_type == "anycubic" && !candidates[index].host.empty())
            return static_cast<int>(index);
    return -1;
}

std::optional<AnycubicPrinterSelection> choose_anycubic_printer(
    const std::vector<AnycubicPrinterCandidate>& candidates,
    const std::string& preset_name,
    bool make_active)
{
    const int index = find_anycubic_printer_candidate(candidates, preset_name);
    if (index < 0)
        return std::nullopt;

    std::string host = candidates[static_cast<size_t>(index)].host;
    boost::trim(host);
    if (boost::starts_with(host, "http://"))
        host.erase(0, 7);
    else if (boost::starts_with(host, "https://"))
        host.erase(0, 8);
    while (!host.empty() && host.back() == '/')
        host.pop_back();
    if (host.empty())
        return std::nullopt;
    return AnycubicPrinterSelection{preset_name, host, make_active};
}

namespace {

std::string safe_config_str(DynamicPrintConfig* config, const char* key)
{
    if (config == nullptr)
        return {};
    if (const auto* opt = config->option<ConfigOptionString>(key); opt != nullptr)
        return opt->value;
    return {};
}

std::string sanitize_anycubic_filename(const std::string& filename)
{
    std::string base = fs::path(filename).filename().string();
    if (base.empty())
        base = "print.gcode";
    return base;
}

bool base64_decode(const std::string& input, std::vector<unsigned char>& out)
{
    std::string padded = input;
    while (padded.size() % 4 != 0)
        padded.push_back('=');
    out.resize(boost::beast::detail::base64::decoded_size(padded.size()));
    auto res = boost::beast::detail::base64::decode(out.data(), padded.data(), padded.size());
    if (!res.second)
        return false;
    out.resize(res.first);
    return true;
}

bool aes128_cbc_decrypt(const std::vector<unsigned char>& ciphertext,
                        const std::string& key_str,
                        const std::string& iv_str,
                        std::string& plaintext)
{
    if (key_str.size() < 16 || iv_str.size() < 16 || ciphertext.empty())
        return false;

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return false;

    bool ok = true;
    int len = 0;
    std::vector<unsigned char> plain(ciphertext.size() + 16);

    const auto* key = reinterpret_cast<const unsigned char*>(key_str.data());
    const auto* iv  = reinterpret_cast<const unsigned char*>(iv_str.data());

    if (EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, iv) != 1)
        ok = false;

    if (ok && EVP_DecryptUpdate(ctx, plain.data(), &len, ciphertext.data(), static_cast<int>(ciphertext.size())) != 1)
        ok = false;
    int plain_len = len;

    if (ok && EVP_DecryptFinal_ex(ctx, plain.data() + len, &len) != 1)
        ok = false;
    plain_len += len;

    EVP_CIPHER_CTX_free(ctx);

    if (!ok)
        return false;

    plain.resize(plain_len);
    plaintext.assign(reinterpret_cast<const char*>(plain.data()), plain.size());
    return true;
}

std::string generate_nonce(size_t len = 6)
{
    static const char charset[] =
        "0123456789"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz";
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<size_t> dist(0, sizeof(charset) - 2);
    std::string s;
    s.reserve(len);
    for (size_t i = 0; i < len; ++i)
        s += charset[dist(gen)];
    return s;
}

std::string generate_uuid()
{
    boost::uuids::random_generator gen;
    return boost::uuids::to_string(gen());
}

std::string mqtt_enc_str(const std::string& str)
{
    std::string out;
    uint16_t len = static_cast<uint16_t>(str.size());
    out.push_back(static_cast<char>((len >> 8) & 0xFF));
    out.push_back(static_cast<char>(len & 0xFF));
    out.append(str);
    return out;
}

std::string mqtt_enc_len(size_t len)
{
    std::string out;
    do {
        uint8_t d = len % 128;
        len /= 128;
        if (len > 0)
            d |= 128;
        out.push_back(static_cast<char>(d));
    } while (len > 0);
    return out;
}

std::string mqtt_build_connect(const std::string& client_id, const std::string& username, const std::string& password)
{
    std::string proto = std::string("\x00\x04MQTT\x04", 6);
    char flags = static_cast<char>(0xc2); // Clean session + Username + Password
    std::string ka = std::string("\x00\x3c", 2); // 60s
    std::string payload = mqtt_enc_str(client_id) + mqtt_enc_str(username) + mqtt_enc_str(password);
    std::string body = proto + flags + ka + payload;
    return std::string("\x10", 1) + mqtt_enc_len(body.size()) + body;
}

std::string mqtt_build_subscribe(uint16_t pid, const std::string& topic)
{
    std::string p;
    p.push_back(static_cast<char>((pid >> 8) & 0xFF));
    p.push_back(static_cast<char>(pid & 0xFF));
    p.append(mqtt_enc_str(topic));
    p.push_back('\x00'); // QoS 0
    return std::string("\x82", 1) + mqtt_enc_len(p.size()) + p;
}

std::string mqtt_build_publish(const std::string& topic, const std::string& payload)
{
    std::string body = mqtt_enc_str(topic) + payload;
    return std::string("\x30", 1) + mqtt_enc_len(body.size()) + body;
}

class MqttTlsSession {
public:
    MqttTlsSession() = default;
    ~MqttTlsSession() { close(); }

    bool connect(const std::string& host, const std::string& port,
                 const std::string& username, const std::string& password,
                 const std::string& cert_pem, const std::string& key_pem,
                 const std::string& client_id, wxString& error_msg)
    {
        boost::system::error_code ec;
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        auto endpoints = resolver.resolve(host, port, ec);
        if (ec) {
            error_msg = GUI::from_u8((boost::format("Resolve failed: %1%") % ec.message()).str());
            return false;
        }

        m_socket = std::make_unique<tcp::socket>(ioc);
        net::connect(*m_socket, endpoints, ec);
        if (ec) {
            error_msg = GUI::from_u8((boost::format("TCP connect to %1%:%2% failed: %3%") % host % port % ec.message()).str());
            return false;
        }

        #if defined(_WIN32)
        DWORD timeout_ms = 5000;
        setsockopt(m_socket->native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        setsockopt(m_socket->native_handle(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
        #else
        struct timeval tv{5, 0};
        setsockopt(m_socket->native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(m_socket->native_handle(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        #endif

        m_ctx = SSL_CTX_new(TLS_client_method());
        if (!m_ctx) {
            error_msg = _(L("Failed to create SSL context."));
            return false;
        }
        SSL_CTX_set_verify(m_ctx, SSL_VERIFY_NONE, nullptr);
        SSL_CTX_set_cipher_list(m_ctx, "DEFAULT:@SECLEVEL=0");

        BIO* bio_cert = BIO_new_mem_buf(cert_pem.data(), static_cast<int>(cert_pem.size()));
        X509* cert = PEM_read_bio_X509(bio_cert, nullptr, nullptr, nullptr);
        BIO_free(bio_cert);
        if (!cert) {
            error_msg = _(L("Failed to parse device certificate from credentials."));
            return false;
        }
        SSL_CTX_use_certificate(m_ctx, cert);
        X509_free(cert);

        BIO* bio_key = BIO_new_mem_buf(key_pem.data(), static_cast<int>(key_pem.size()));
        EVP_PKEY* pkey = PEM_read_bio_PrivateKey(bio_key, nullptr, nullptr, nullptr);
        BIO_free(bio_key);
        if (!pkey) {
            error_msg = _(L("Failed to parse device private key from credentials."));
            return false;
        }
        SSL_CTX_use_PrivateKey(m_ctx, pkey);
        EVP_PKEY_free(pkey);

        m_ssl = SSL_new(m_ctx);
        #if defined(_WIN32)
        SSL_set_fd(m_ssl, static_cast<int>(m_socket->native_handle()));
        #else
        SSL_set_fd(m_ssl, m_socket->native_handle());
        #endif

        if (SSL_connect(m_ssl) <= 0) {
            error_msg = _(L("TLS handshake failed with printer MQTT broker."));
            return false;
        }

        std::string conn_pkt = mqtt_build_connect(client_id, username, password);
        if (SSL_write(m_ssl, conn_pkt.data(), static_cast<int>(conn_pkt.size())) <= 0) {
            error_msg = _(L("Failed to send MQTT CONNECT."));
            return false;
        }

        char buf[64];
        int read_len = SSL_read(m_ssl, buf, sizeof(buf));
        if (read_len < 4 || static_cast<unsigned char>(buf[0]) != 0x20 || buf[3] != 0x00) {
            error_msg = GUI::from_u8((boost::format("MQTT CONNACK failed (rc=%1%)") % (read_len >= 4 ? static_cast<int>(buf[3]) : -1)).str());
            return false;
        }

        return true;
    }

    bool subscribe(uint16_t pid, const std::string& topic, wxString& error_msg)
    {
        if (!m_ssl) return false;
        std::string sub_pkt = mqtt_build_subscribe(pid, topic);
        if (SSL_write(m_ssl, sub_pkt.data(), static_cast<int>(sub_pkt.size())) <= 0) {
            error_msg = _(L("Failed to send MQTT SUBSCRIBE."));
            return false;
        }
        char buf[64];
        int read_len = SSL_read(m_ssl, buf, sizeof(buf));
        if (read_len < 3 || static_cast<unsigned char>(buf[0]) != 0x90) {
            error_msg = _(L("MQTT SUBACK failed."));
            return false;
        }
        return true;
    }

    bool publish(const std::string& topic, const std::string& payload, wxString& error_msg)
    {
        if (!m_ssl) return false;
        std::string pub_pkt = mqtt_build_publish(topic, payload);
        if (SSL_write(m_ssl, pub_pkt.data(), static_cast<int>(pub_pkt.size())) <= 0) {
            error_msg = _(L("Failed to send MQTT PUBLISH."));
            return false;
        }
        return true;
    }

    bool read_json_response(std::string& out_json_str, int timeout_sec = 4)
    {
        if (!m_ssl) return false;
        std::string accum;
        char buf[4096];
        auto start_time = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start_time < std::chrono::seconds(timeout_sec)) {
            int bytes = SSL_read(m_ssl, buf, sizeof(buf));
            if (bytes > 0) {
                accum.append(buf, bytes);
                auto json_pos = accum.find("{\"");
                if (json_pos != std::string::npos) {
                    for (size_t end_pos = accum.size(); end_pos > json_pos; --end_pos) {
                        if (accum[end_pos - 1] == '}') {
                            std::string candidate = accum.substr(json_pos, end_pos - json_pos);
                            auto parsed = json::parse(candidate, nullptr, false, true);
                            if (!parsed.is_discarded() && parsed.is_object()) {
                                out_json_str = std::move(candidate);
                                return true;
                            }
                        }
                    }
                }
            } else {
                int ssl_err = SSL_get_error(m_ssl, bytes);
                if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
                break;
            }
        }
        return false;
    }

    void close()
    {
        if (m_ssl) {
            SSL_shutdown(m_ssl);
            SSL_free(m_ssl);
            m_ssl = nullptr;
        }
        if (m_ctx) {
            SSL_CTX_free(m_ctx);
            m_ctx = nullptr;
        }
        if (m_socket) {
            try {
                boost::system::error_code ec;
                m_socket->shutdown(tcp::socket::shutdown_both, ec);
                m_socket->close(ec);
            } catch (...) {}
            // Do not delete or reset socket pointer synchronously while Windows IOCP may have pending operations
            auto leaked_sock = m_socket.release();
            (void)leaked_sock;
        }
    }

private:
    std::unique_ptr<tcp::socket> m_socket;
    SSL_CTX* m_ctx{nullptr};
    SSL* m_ssl{nullptr};
};

} // namespace

AnycubicLink::AnycubicLink(DynamicPrintConfig *config)
    : m_port("18910")
{
    std::string raw_host = safe_config_str(config, "print_host");
    boost::trim(raw_host);

    // Strip http:// or https://
    if (boost::starts_with(raw_host, "http://"))
        raw_host = raw_host.substr(7);
    else if (boost::starts_with(raw_host, "https://"))
        raw_host = raw_host.substr(8);

    // Split host:port if user entered custom port
    auto colon_pos = raw_host.find(':');
    if (colon_pos != std::string::npos) {
        m_host = raw_host.substr(0, colon_pos);
        m_port = raw_host.substr(colon_pos + 1);
    } else {
        m_host = raw_host;
    }

}

void reconcile_anycubic_lan_bridge(DynamicPrintConfig* config)
{
    if (config == nullptr) {
        shutdown_anycubic_lan_bridge();
        return;
    }
    const auto* host_type = config->option<ConfigOptionEnum<PrintHostType>>("host_type");
    if (host_type == nullptr || host_type->value != htAnycubic) {
        shutdown_anycubic_lan_bridge();
        return;
    }
    start_anycubic_bridge_watchdog();
    ensure_anycubic_bridge(Http::get_host_from_url(safe_config_str(config, "print_host")));
}

bool activate_anycubic_lan_bridge(const std::string& host)
{
    start_anycubic_bridge_watchdog();
    return ensure_anycubic_bridge(Http::get_host_from_url(host));
}

std::string anycubic_lan_bridge_host()
{
    std::lock_guard<std::mutex> lock(g_anycubic_bridge_mutex);
    return g_anycubic_bridge_host;
}

std::string anycubic_lan_bridge_token()
{
    std::lock_guard<std::mutex> lock(g_anycubic_bridge_mutex);
    if (g_anycubic_bridge_token.empty())
        g_anycubic_bridge_token = read_anycubic_bridge_token();
    return g_anycubic_bridge_token;
}

void shutdown_anycubic_lan_bridge()
{
    stop_anycubic_bridge_watchdog();
    std::lock_guard<std::mutex> lock(g_anycubic_bridge_mutex);
    if (g_anycubic_bridge_process && g_anycubic_bridge_process->running()) {
        try {
            auto request = Http::post("http://127.0.0.1:18988/shutdown");
            request.header("X-OrcaCubic-Token", g_anycubic_bridge_token)
                .set_post_body(std::string("{}"))
                .timeout_connect(1)
                .timeout_max(2)
                .perform_sync();
        } catch (...) {}
        for (int attempt = 0; attempt < 20 && g_anycubic_bridge_process->running(); ++attempt)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (g_anycubic_bridge_process->running())
            g_anycubic_bridge_process->terminate();
        g_anycubic_bridge_process->wait();
    }
    g_anycubic_bridge_process.reset();
    g_anycubic_bridge_host.clear();
    g_anycubic_bridge_token.clear();
}

std::string AnycubicLink::make_url(const std::string& path) const
{
    std::string clean_path = path;
    if (!clean_path.empty() && clean_path[0] == '/')
        clean_path = clean_path.substr(1);
    return (boost::format("http://%1%:%2%/%3%") % m_host % m_port % clean_path).str();
}

std::string AnycubicLink::get_print_host_webui(DynamicPrintConfig *config)
{
    if (config == nullptr)
        return {};

    std::string webui = safe_config_str(config, "print_host_webui");
    if (!webui.empty())
        return webui;

    boost::filesystem::path local_html = boost::filesystem::path(Slic3r::resources_dir()) / "web" / "anycubic" / "workbench.html";
    if (boost::filesystem::exists(local_html)) {
        std::string p = local_html.generic_string();
        if (!p.empty() && p[0] != '/')
            p = "/" + p;
        return "file://" + p;
    }

    return "https://cloud-universe.anycubic.com/w/p/AcOrcaWeb/workbench/";
}

bool AnycubicLink::query_info(wxString& error_msg) const
{
    if (m_host.empty()) {
        error_msg = _(L("Printer host IP address is empty."));
        return false;
    }

    auto url = make_url("info");
    bool success = false;
    std::string response_body;

    auto http = Http::get(url);
    http.header("User-Agent", "AnycubicSlicerNext/2.0.0.2")
        .timeout_connect(5)
        .timeout_max(15)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                response_body = std::move(body);
                success = true;
            } else {
                error_msg = GUI::from_u8((boost::format("HTTP status %1%") % status).str());
            }
        })
        .on_error([&](std::string body, std::string error, unsigned status) {
            error_msg = GUI::from_u8((boost::format("%1% (HTTP %2%)") % error % status).str());
        })
        .perform_sync();

    if (!success)
        return false;

    auto parsed = json::parse(response_body, nullptr, false, true);
    if (parsed.is_discarded() || !parsed.is_object()) {
        error_msg = _(L("Invalid JSON response from printer info endpoint."));
        return false;
    }

    auto* self = const_cast<AnycubicLink*>(this);
    self->m_token       = parsed.value("token", "");
    self->m_mode_id     = parsed.value("modelId", "");
    self->m_device_name = parsed.value("deviceName", parsed.value("modelName", "Anycubic Printer"));
    self->m_cn          = parsed.value("cn", "");
    self->m_ctrl_url    = parsed.value("ctrlInfoUrl", "");

    return true;
}

bool AnycubicLink::fetch_credentials(wxString& error_msg) const
{
    if (m_token.empty()) {
        if (!query_info(error_msg))
            return false;
    }

    if (m_token.size() < 16) {
        error_msg = _(L("Printer token is too short or invalid for signature."));
        return false;
    }

    uint64_t ts = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string nonce = generate_nonce(6);
    std::string token_prefix_md5 = md5_hex(m_token.substr(0, 16));
    std::string sign = md5_hex(token_prefix_md5 + std::to_string(ts) + nonce);
    std::string did = "orca-" + (m_cn.empty() ? generate_nonce(8) : m_cn);

    std::string ctrl_base = m_ctrl_url.empty() ? make_url("ctrl") : m_ctrl_url;
    std::string ctrl_url = (boost::format("%1%?ts=%2%&nonce=%3%&sign=%4%&did=%5%")
        % ctrl_base % ts % nonce % sign % did).str();

    bool success = false;
    std::string response_body;

    auto http = Http::post(ctrl_url);
    http.header("User-Agent", "AnycubicSlicerNext/2.0.0.2")
        .header("Content-Length", "0")
        .timeout_connect(5)
        .timeout_max(15)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                response_body = std::move(body);
                success = true;
            } else {
                error_msg = GUI::from_u8((boost::format("HTTP %1%: %2%") % status % body).str());
            }
        })
        .on_error([&](std::string body, std::string error, unsigned status) {
            error_msg = GUI::from_u8((boost::format("%1% (HTTP %2%)") % error % status).str());
        })
        .perform_sync();

    if (!success)
        return false;

    auto parsed = json::parse(response_body, nullptr, false, true);
    if (parsed.is_discarded() || !parsed.contains("data") || !parsed["data"].is_object()) {
        error_msg = _(L("Invalid response from /ctrl endpoint."));
        return false;
    }

    std::string encrypted_b64 = parsed["data"].value("info", "");
    std::string iv_str = parsed["data"].value("token", "");
    if (encrypted_b64.empty() || iv_str.empty()) {
        error_msg = _(L("Missing encrypted credential payload or IV in /ctrl response."));
        return false;
    }

    std::vector<unsigned char> ciphertext;
    if (!base64_decode(encrypted_b64, ciphertext)) {
        error_msg = _(L("Failed to decode base64 credential payload from /ctrl."));
        return false;
    }

    std::string key_str = m_token.size() >= 32 ? m_token.substr(16, 16) : m_token.substr(16);
    std::string decrypted_json;
    if (!aes128_cbc_decrypt(ciphertext, key_str, iv_str, decrypted_json)) {
        error_msg = _(L("Failed to decrypt credentials from /ctrl response."));
        return false;
    }

    auto cred_json = json::parse(decrypted_json, nullptr, false, true);
    if (cred_json.is_discarded() || !cred_json.is_object()) {
        error_msg = _(L("Failed to parse decrypted credentials JSON."));
        return false;
    }

    auto* self = const_cast<AnycubicLink*>(this);
    self->m_device_id  = cred_json.value("deviceId", "");
    self->m_mode_id    = cred_json.value("modeId", cred_json.value("modelId", self->m_mode_id));
    self->m_broker     = cred_json.value("broker", "");
    self->m_username   = cred_json.value("username", "");
    self->m_password   = cred_json.value("password", "");
    self->m_device_crt = cred_json.value("devicecrt", "");
    self->m_device_pk  = cred_json.value("devicepk", "");
    if (cred_json.contains("modelName") && !cred_json["modelName"].get<std::string>().empty())
        self->m_device_name = cred_json["modelName"].get<std::string>();

    BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Credential handshake succeeded for configured printer";
    return true;
}

bool AnycubicLink::fetch_upload_url_via_mqtt(std::string& upload_token, wxString& error_msg) const
{
    // First, check if our high-performance local LAN bridge daemon is running on localhost
    // which maintains a robust persistent MQTT TLS connection and always has the latest upload URL.
    try {
        auto http_local = Http::get("http://127.0.0.1:18988/upload-token");
        bool local_ok = false;
        std::string local_body;
        http_local.header("X-OrcaCubic-Token", anycubic_lan_bridge_token())
                  .timeout_connect(1)
                  .timeout_max(2)
                  .on_complete([&](std::string body, unsigned status) {
                      if (status == 200) {
                          local_ok = true;
                          local_body = std::move(body);
                      }
                  })
                  .perform_sync();
        if (local_ok) {
            auto parsed = json::parse(local_body, nullptr, false, true);
            if (!parsed.is_discarded() && parsed.value("ip", "") == m_host) {
                std::string token_value = parsed.value("upload_token", "");
                if (!token_value.empty()) {
                    upload_token = std::move(token_value);
                    const_cast<AnycubicLink*>(this)->m_upload_token = upload_token;
                    BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Acquired session upload token via local LAN bridge: [REDACTED]";
                    return true;
                }
            }
        }
    } catch (...) {}

    if (m_device_id.empty() || m_username.empty() || m_device_crt.empty() || m_device_pk.empty()) {
        if (!fetch_credentials(error_msg))
            return false;
    }

    std::string mqtt_port = "9883";
    if (!m_broker.empty()) {
        auto colon = m_broker.rfind(':');
        if (colon != std::string::npos)
            mqtt_port = m_broker.substr(colon + 1);
    }

    std::string client_id = "orca-" + (m_device_id.size() >= 8 ? m_device_id.substr(0, 8) : generate_nonce(8));
    auto mqtt = std::make_shared<MqttTlsSession>();
    if (!mqtt->connect(m_host, mqtt_port, m_username, m_password, m_device_crt, m_device_pk, client_id, error_msg)) {
        BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] MQTT connect failed during upload token fetch: " << error_msg.ToUTF8().data();
        return false;
    }

    std::string sub_topic = (boost::format("anycubic/anycubicCloud/v1/printer/public/%1%/%2%/#") % m_mode_id % m_device_id).str();
    if (!mqtt->subscribe(1, sub_topic, error_msg))
        return false;

    std::string pub_topic = (boost::format("anycubic/anycubicCloud/v1/slicer/printer/%1%/%2%/info") % m_mode_id % m_device_id).str();
    json query_req = {
        {"type", "info"},
        {"action", "query"},
        {"msgid", generate_uuid()},
        {"timestamp", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()},
        {"data", json::object()}
    };

    if (!mqtt->publish(pub_topic, query_req.dump(), error_msg))
        return false;

    std::string resp_json;
    if (mqtt->read_json_response(resp_json, 4)) {
        auto parsed = json::parse(resp_json, nullptr, false, true);
        if (!parsed.is_discarded() && parsed.contains("data") && parsed["data"].is_object() && parsed["data"].contains("urls")) {
            std::string file_upload_url = parsed["data"]["urls"].value("fileUploadurl", "");
            auto s_idx = file_upload_url.find("?s=");
            if (s_idx != std::string::npos) {
                upload_token = file_upload_url.substr(s_idx + 3);
                const_cast<AnycubicLink*>(this)->m_upload_token = upload_token;
                BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Acquired session upload token via MQTT info report: [REDACTED]";
                return true;
            }
        }
    }

    error_msg = _(L("No upload token received from MQTT info report."));
    return false;
}

bool AnycubicLink::start_print(wxString& error_msg, const std::string& filename, const PrintHostUpload& upload_data,
                               const fs::path& uploaded_source_path) const
{
    bool use_ams = upload_data.extended("use_ams") != "0";
    json ams_box_mapping = json::array();

    std::string custom_mapping = upload_data.extended("ams_mapping");
    if (!custom_mapping.empty()) {
        try {
            ams_box_mapping = json::parse(custom_mapping);
            if (!ams_box_mapping.empty())
                use_ams = true;
        } catch (...) {}
    }

    BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Starting print for " << filename << " with use_ams=" << use_ams
                            << ", mapping=" << ams_box_mapping.dump();

    if (use_ams && ams_box_mapping.empty()) {
        auto parse_rgb = [](const std::string& hex, int& r, int& g, int& b) {
            std::string h = hex;
            if (!h.empty() && h[0] == '#') h = h.substr(1);
            if (h.size() >= 6) {
                try {
                    r = std::stoi(h.substr(0, 2), nullptr, 16);
                    g = std::stoi(h.substr(2, 2), nullptr, 16);
                    b = std::stoi(h.substr(4, 2), nullptr, 16);
                } catch (...) { r = 35; g = 163; b = 199; }
            } else {
                r = 35; g = 163; b = 199;
            }
        };

        // If plate_extruders was explicitly resolved by the slicer (e.g. "1,4")
        std::string extruders_str = upload_data.extended("plate_extruders");
        std::vector<int> used_extruders;
        if (!extruders_str.empty()) {
            std::vector<std::string> tokens;
            boost::split(tokens, extruders_str, boost::is_any_of(","));
            for (const auto& tok : tokens) {
                try {
                    int val = std::stoi(tok);
                    if (val >= 1 && val <= 4)
                        used_extruders.push_back(val);
                } catch (...) {}
            }
        }

        if (GUI::wxGetApp().preset_bundle) {
            auto full_cfg = GUI::wxGetApp().preset_bundle->full_config();
            const auto* colors = full_cfg.option<ConfigOptionStrings>("filament_colour");
            const auto* types  = full_cfg.option<ConfigOptionStrings>("filament_type");
            
            if (!used_extruders.empty()) {
                // Map only the specific extruders used by this print plate
                for (int ext_1based : used_extruders) {
                    size_t idx = static_cast<size_t>(ext_1based - 1); // 0-based
                    std::string c_hex = (colors && idx < colors->values.size()) ? colors->values[idx] : "#23a3c7";
                    std::string m_type = (types && idx < types->values.size()) ? types->values[idx] : "PLA";
                    int r = 35, g = 163, b = 199;
                    parse_rgb(c_hex, r, g, b);
                    ams_box_mapping.push_back({
                        {"ams_index", static_cast<int>(idx)},    // maps to ACE Pro slot index (0 = slot 1, 3 = slot 4)
                        {"paint_index", static_cast<int>(idx)},  // matches G-code extruder index T0, T3
                        {"material_type", m_type},
                        {"ams_color", {r, g, b}},
                        {"paint_color", {r, g, b}}
                    });
                }
            } else {
                // Default full 4-slot 1-to-1 mapping
                size_t count = colors ? colors->values.size() : (types ? types->values.size() : 4);
                count = std::min(count, size_t(4));
                for (size_t i = 0; i < count; ++i) {
                    std::string c_hex = (colors && i < colors->values.size()) ? colors->values[i] : "#23a3c7";
                    std::string m_type = (types && i < types->values.size()) ? types->values[i] : "PLA";
                    int r = 35, g = 163, b = 199;
                    parse_rgb(c_hex, r, g, b);
                    ams_box_mapping.push_back({
                        {"ams_index", static_cast<int>(i)},
                        {"paint_index", static_cast<int>(i)},
                        {"material_type", m_type},
                        {"ams_color", {r, g, b}},
                        {"paint_color", {r, g, b}}
                    });
                }
            }
        }
        if (ams_box_mapping.empty()) {
            for (int i = 0; i < 4; ++i) {
                ams_box_mapping.push_back({
                    {"ams_index", i},
                    {"paint_index", i},
                    {"material_type", "PLA"},
                    {"ams_color", {35, 163, 199}},
                    {"paint_color", {35, 163, 199}}
                });
            }
        }
    }

    const auto read_toggle = [&upload_data](const char* key, bool fallback) {
        const std::string value = upload_data.extended(key);
        return value.empty() ? fallback : value == "1";
    };
    const AnycubicTaskSettings task_settings = build_anycubic_task_settings({
        read_toggle("auto_leveling", true),
        read_toggle("vibration_compensation", false),
        read_toggle("flow_calibration", false),
        read_toggle("timelapse", false)
    });

    // First, attempt to trigger print via our local daemon if available
    try {
        auto http_local = Http::post("http://127.0.0.1:18988/control");
        json ctrl_data = {
            {"action", "start_print_job"},
            {"filename", filename},
            {"use_ams", use_ams},
            {"ams_box_mapping", ams_box_mapping},
            {"pre_engage_filament", read_toggle("pre_engage_filament", true)},
            {"initial_slot", upload_data.extended("initial_slot")},
            {"estimated_print_time_min", upload_data.extended("estimated_print_time_min")},
            {"estimated_print_time_dhms", upload_data.extended("estimated_print_time_dhms")},
            {"estimated_cost", upload_data.extended("estimated_cost")},
            {"estimated_weight_g", upload_data.extended("estimated_weight_g")},
            {"estimated_filament_mm", upload_data.extended("estimated_filament_mm")},
            {"task_settings", {
                {"auto_leveling", task_settings.auto_leveling},
                {"vibration_compensation", task_settings.vibration_compensation},
                {"flow_calibration", task_settings.flow_calibration},
                {"timelapse", task_settings.timelapse_status}
            }}
        };
        bool local_ok = false;
        std::string local_body;
        http_local.header("Content-Type", "application/json")
                  .header("X-OrcaCubic-Token", anycubic_lan_bridge_token())
                  .set_post_body(ctrl_data.dump())
                  .timeout_connect(1)
                  .timeout_max(3)
                  .on_complete([&](std::string body, unsigned status) {
                      if (status == 200) {
                          local_ok = true;
                          local_body = std::move(body);
                      }
                  })
                  .perform_sync();
        if (local_ok) {
            auto parsed = json::parse(local_body, nullptr, false, true);
            if (!parsed.is_discarded() && parsed.value("status", "") == "ok" && parsed.value("ip", "") == m_host) {
                BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Successfully triggered print via local LAN bridge: " << filename;
                return true;
            }
        }
    } catch (...) {}

    if (m_device_id.empty() || m_username.empty() || m_device_crt.empty() || m_device_pk.empty()) {
        if (!fetch_credentials(error_msg))
            return false;
    }

    std::string mqtt_port = "9883";
    if (!m_broker.empty()) {
        auto colon = m_broker.rfind(':');
        if (colon != std::string::npos)
            mqtt_port = m_broker.substr(colon + 1);
    }

    std::string client_id = "orca-" + (m_device_id.size() >= 8 ? m_device_id.substr(0, 8) : generate_nonce(8));
    auto mqtt = std::make_shared<MqttTlsSession>();
    if (!mqtt->connect(m_host, mqtt_port, m_username, m_password, m_device_crt, m_device_pk, client_id, error_msg)) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] MQTT connect failed for start_print: " << error_msg.ToUTF8().data();
        return false;
    }

    std::string sub_topic = (boost::format("anycubic/anycubicCloud/v1/printer/public/%1%/%2%/#") % m_mode_id % m_device_id).str();
    wxString sub_err;
    mqtt->subscribe(1, sub_topic, sub_err);

    std::string pub_topic = (boost::format("anycubic/anycubicCloud/v1/slicer/printer/%1%/%2%/print") % m_mode_id % m_device_id).str();

    size_t file_size = 0;
    try {
        file_size = fs::file_size(uploaded_source_path);
    } catch (...) {}

    std::string file_md5;
    try {
        std::string src_path = uploaded_source_path.string();
        bbl_calc_md5(src_path, file_md5);
        boost::algorithm::to_lower(file_md5);
    } catch (...) {}

    // Like Anycubic Slicer Next, start a .gcode.3mf under its own name, so the printer prepares the job
    // from the 3MF metadata.
    const std::string& internal_filename = filename;

    json payload = {
        {"type", "print"},
        {"action", "start"},
        {"msgid", generate_uuid()},
        {"timestamp", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()},
        {"data", {
            {"taskid", "-1"},
            {"filename", internal_filename},
            {"url", ""},
            {"md5", file_md5},
            {"filepath", nullptr},
            {"filetype", 1},
            {"project_type", 1},
            {"filesize", file_size},
            {"ams_settings", {
                {"use_ams", use_ams},
                {"ams_box_mapping", ams_box_mapping}
            }},
            {"task_settings", {
                {"auto_leveling", task_settings.auto_leveling},
                {"vibration_compensation", task_settings.vibration_compensation},
                {"flow_calibration", task_settings.flow_calibration},
                {"dry_mode", 0},
                {"ai_settings", {{"status", 0}, {"count", 0}, {"type", 0}}},
                {"timelapse", {{"status", task_settings.timelapse_status}, {"count", 0}, {"type", 0}}},
                {"drying_settings", {{"status", 0}, {"target_temp", 0}, {"duration", 0}, {"remain_time", 0}}},
                {"model_objects_skip_parts", json::array()}
            }}
        }}
    };

    BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Sending print start command for " << filename << " to " << pub_topic;
    if (!mqtt->publish(pub_topic, payload.dump(), error_msg)) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] Failed to publish start_print command: " << error_msg.ToUTF8().data();
        return false;
    }

    std::string print_ack_json;
    if (mqtt->read_json_response(print_ack_json, 3)) {
        BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Received response after print start: " << print_ack_json;
    }

    return true;
}

bool AnycubicLink::test(wxString &curl_msg) const
{
    BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] test() start for host " << m_host << ":" << m_port;
    wxString error;
    if (!query_info(error)) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] query_info failed: " << error.ToUTF8().data();
        curl_msg = error;
        return false;
    }

    if (!fetch_credentials(error)) {
        BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] fetch_credentials failed: " << error.ToUTF8().data();
        curl_msg = error;
        return false;
    }

    curl_msg = GUI::from_u8((boost::format("%1% (Model ID: %2%, Device ID: %3%, CN: %4%)") % m_device_name % m_mode_id % m_device_id % m_cn).str());
    BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] test() success: " << curl_msg.ToUTF8().data();
    return true;
}

wxString AnycubicLink::get_test_ok_msg() const
{
    return GUI::from_u8((boost::format(_utf8(L("Connected to %1% successfully over LAN."))) % m_device_name).str());
}

wxString AnycubicLink::get_test_failed_msg(wxString &msg) const
{
    return GUI::from_u8((boost::format(_utf8(L("Could not connect to Anycubic printer at %1%:%2%: %3%"))) % m_host % m_port % msg.ToUTF8().data()).str());
}

static void save_dev_copy_of_uploaded_file(const fs::path& upload_file_path)
{
#ifdef ORCACUBIC_DEV_BUILD
    try {
        boost::system::error_code ec;
        fs::path dev_dir = "X:/code/marcodiniz/OrcaCubic";
        if (!fs::exists(dev_dir, ec)) {
            return; // Developer environment only
        }

        std::string ext = upload_file_path.extension().string();
        boost::to_lower(ext);

        bool is_zip = (ext == ".3mf");
        if (!is_zip) {
            std::ifstream test_in(upload_file_path.string(), std::ios::binary);
            if (test_in) {
                char magic[4] = {0};
                test_in.read(magic, 4);
                if (test_in.gcount() == 4 && magic[0] == 'P' && magic[1] == 'K' && magic[2] == 0x03 && magic[3] == 0x04) {
                    is_zip = true;
                }
            }
        }

        fs::path target_archive = dev_dir / (is_zip ? "last_remote_print_processed.3mf" : "last_remote_print_processed.gcode");
        fs::copy_file(upload_file_path, target_archive, fs::copy_options::overwrite_existing, ec);

        if (is_zip) {
            mz_zip_archive reader;
            mz_zip_zero_struct(&reader);
            if (mz_zip_reader_init_file(&reader, upload_file_path.string().c_str(), 0)) {
                const mz_uint num_files = mz_zip_reader_get_num_files(&reader);
                for (mz_uint i = 0; i < num_files; ++i) {
                    mz_zip_archive_file_stat stat;
                    if (mz_zip_reader_file_stat(&reader, i, &stat) && boost::ends_with(std::string(stat.m_filename), ".gcode")) {
                        size_t uncomp_size = 0;
                        void* data = mz_zip_reader_extract_file_to_heap(&reader, stat.m_filename, &uncomp_size, 0);
                        if (data) {
                            fs::path target_gcode = dev_dir / "last_remote_print_processed.gcode";
                            std::ofstream out(target_gcode.string(), std::ios::binary);
                            if (out) {
                                out.write(static_cast<const char*>(data), uncomp_size);
                                out.close();
                                BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Saved extracted dev G-code to: " << target_gcode.string();
                            }
                            free(data);
                            break;
                        }
                    }
                }
                mz_zip_reader_end(&reader);
            }
        } else {
            BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Saved dev G-code to: " << target_archive.string();
        }
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] Could not save dev copy: " << e.what();
    }
#else
    (void) upload_file_path;
#endif
}

bool AnycubicLink::upload(PrintHostUpload upload_data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn info_fn) const
{
    wxString query_err;
    if (!query_info(query_err)) {
        error_fn(GUI::from_u8((boost::format("Failed to reach printer before upload: %1%") % query_err.ToUTF8().data()).str()));
        return false;
    }

    // Ensure we have device credentials and MQTT parameters
    wxString cred_err;
    if (m_device_id.empty() && !fetch_credentials(cred_err)) {
        BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] Credential fetch warning: " << cred_err.ToUTF8().data();
    }

    // Acquire session upload token via MQTT info query
    std::string upload_token;
    wxString mqtt_err;
    if (!fetch_upload_url_via_mqtt(upload_token, mqtt_err)) {
        BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] MQTT upload token fetch warning: " << mqtt_err.ToUTF8().data();
        upload_token = m_token;
    }

    std::string upload_filename = sanitize_anycubic_filename(upload_data.upload_path.string());
    fs::path upload_file_path = upload_data.source_path;
    fs::path temp_modified_file;

    // Anycubic firmware expects the first plate's G-code at Metadata/plate_1.gcode.
    // When the user prints a different plate (e.g. plate 4), the 3MF contains
    // plate_4.gcode instead. Rename it to plate_1.gcode so the printer can find it.
    if (upload_data.use_3mf) {
        std::string rename_err;
        fs::path renamed_file;
        if (rename_plate_to_first_in_3mf(upload_data.source_path, renamed_file, rename_err)) {
            upload_file_path = renamed_file;
            temp_modified_file = renamed_file;
            BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Renamed plate to plate_1 in 3MF: " << renamed_file.string();
        } else {
            BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] Plate rename not needed or failed: " << rename_err;
        }
    } else {
        // Standalone .gcode file: write the metadata Anycubic Slicer Next writes (signature, paint_info, statistics...)
        std::ifstream full_in(upload_file_path.string(), std::ios::binary);
        if (full_in) {
            {
                std::string full_content((std::istreambuf_iterator<char>(full_in)), std::istreambuf_iterator<char>());
                full_in.close();
                if (ensure_anycubic_gcode_header_in_text(full_content)) {
                    boost::system::error_code ec;
                    fs::path temp_dir = boost::filesystem::temp_directory_path(ec);
                    if (ec) temp_dir = fs::path(getenv("TEMP") ? getenv("TEMP") : ".");
                    fs::path gcode_header_file = temp_dir / (boost::format("orcacubic_header_%1%.gcode") % std::chrono::steady_clock::now().time_since_epoch().count()).str();
                    std::ofstream out(gcode_header_file.string(), std::ios::binary);
                    if (out) {
                        out.write(full_content.data(), full_content.size());
                        out.close();
                        upload_file_path = gcode_header_file;
                        temp_modified_file = gcode_header_file;
                        BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Wrote Anycubic metadata into uploaded G-code: " << gcode_header_file.string();
                    }
                }
            }
        }
    }

    const bool is_start_print = (upload_data.post_action == PrintHostPostUploadAction::StartPrint);
    bool pre_engage = is_start_print && (upload_data.extended("pre_engage_filament") != "0");
    // Only when the send dialog asks: it knows whether the slot the printer loads is the starting one.
    bool skip_first_toolchange = is_start_print && upload_data.extended("skip_first_toolchange") == "1";
    std::string custom_script = upload_data.extended("skip_first_toolchange_script");
    if (custom_script.empty()) {
        custom_script = "M83\nG28 X\nG1 E40 F300\nM106 S229\nM400 P2000\nG1 X20 F15000\nG28 X\n";
    }
    bool toolchange_skipped = false;
    if (skip_first_toolchange && pre_engage) {
        std::string strip_err;
        if (process_gcode_to_skip_first_toolchange(upload_file_path, temp_modified_file, strip_err, custom_script)) {
            upload_file_path = temp_modified_file;
            toolchange_skipped = true;
            BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Skipped first tool change with custom script: " << temp_modified_file.string();
        } else {
            BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] First tool change skipping omitted: " << strip_err;
        }
    }

    bool save_dev_copy = false;
#ifdef ORCACUBIC_DEV_BUILD
    save_dev_copy = upload_data.extended("save_dev_copy") == "1";
#endif
    if (save_dev_copy) {
        save_dev_copy_of_uploaded_file(upload_file_path);
    }

    std::string file_size_str;
    try {
        file_size_str = std::to_string(fs::file_size(upload_file_path));
    } catch (...) {
        file_size_str = "0";
    }

    std::string upload_endpoint = "gcode_upload";
    if (!upload_token.empty())
        upload_endpoint += "?s=" + upload_token;

    auto url = make_url(upload_endpoint);
    bool upload_ok = false;
    std::string response_payload;

    BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Uploading file " << upload_filename << " (" << file_size_str << " bytes) to configured printer";
    info_fn("AnycubicLink", GUI::from_u8((boost::format(_utf8(L("Uploading %1% to printer..."))) % upload_filename).str()));

    auto http = Http::post(url);
    http.header("User-Agent", "AnycubicSlicerNext/2.0.0.2")
        .header("X-BBL-Client-Name", "AnycubicSlicerNext")
        .header("X-BBL-Client-Type", "slicer")
        .header("X-BBL-Client-Version", "01.03.09.04")
        .header("X-File-Length", file_size_str)
        .timeout_connect(10)
        .timeout_max(600)
        .form_add("filename", upload_filename)
        .form_add_file("gcode", upload_file_path.string(), upload_filename)
        .on_complete([&](std::string body, unsigned status) {
            BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Upload complete with status " << status << ", body: " << body;
            if (status == 200) {
                upload_ok = true;
                response_payload = std::move(body);
            } else {
                error_fn(GUI::from_u8((boost::format("Printer upload returned HTTP %1%: %2%") % status % body).str()));
            }
        })
        .on_error([&](std::string body, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(error) << "[AnycubicLink] Upload error: " << error << " HTTP " << status;
            error_fn(GUI::from_u8((boost::format("Upload failed: %1% (HTTP %2%)") % error % status).str()));
        })
        .on_progress([&](Http::Progress progress, bool& cancel) {
            progress_fn(std::move(progress), cancel);
            if (cancel)
                upload_ok = false;
        })
        .perform_sync();

    if (!upload_ok) {
        if (!temp_modified_file.empty()) {
            boost::system::error_code ec;
            fs::remove(temp_modified_file, ec);
        }
        return false;
    }

    if (is_start_print) {
        std::string initial_slot_str = upload_data.extended("initial_slot");
        bool channel_confirmed = false;
        if (pre_engage && !initial_slot_str.empty()) {
            try {
                int slot_idx = std::stoi(initial_slot_str);
                if (slot_idx >= 0 && slot_idx <= 3) {
                    bool already_engaged = false;
                    try {
                        auto check_req = Http::get("http://127.0.0.1:18988/status");
                        check_req.header("X-OrcaCubic-Token", anycubic_lan_bridge_token())
                                 .timeout_connect(1)
                                 .timeout_max(2)
                                 .on_complete([&](std::string body, unsigned status) {
                                     if (status == 200) {
                                         try {
                                             json j = json::parse(body);
                                             int curr_ch = j.value("channel_index", -1);
                                             int ch_status = j.value("channel_status", -1);
                                             int feed_cur_status = 0;
                                             if (j.contains("feed_status") && j["feed_status"].is_object()) {
                                                 feed_cur_status = j["feed_status"].value("current_status", 0);
                                             }
                                             std::string pstate = "free";
                                             if (j.contains("state")) {
                                                 if (j["state"].is_string()) {
                                                     pstate = j["state"].get<std::string>();
                                                 } else if (j["state"].is_number()) {
                                                     int sn = j["state"].get<int>();
                                                     pstate = (sn == 0) ? "free" : std::to_string(sn);
                                                 }
                                             }
                                             boost::to_lower(pstate);
                                             bool is_idle = (pstate == "free" || pstate == "ready" || pstate == "idle"
                                                          || pstate == "standby" || pstate == "finish" || pstate == "completed"
                                                          || pstate == "stop" || pstate == "stopped");
                                             if (curr_ch == slot_idx && ch_status == 0 && feed_cur_status == 0 && is_idle) {
                                                 already_engaged = true;
                                             }
                                         } catch (...) {}
                                     }
                                 })
                                 .perform_sync();
                    } catch (...) {}

                    if (already_engaged) {
                        BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Filament slot " << slot_idx << " is already engaged in extruder and idle; skipping switch.";
                        channel_confirmed = true;
                    } else {
                        BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Triggering pre-engage filament slot " << slot_idx << "...";
                        info_fn("AnycubicLink", GUI::from_u8((boost::format(_utf8(L("Pre-engaging filament slot %1%..."))) % (slot_idx + 1)).str()));
                        auto http_ext = Http::post("http://127.0.0.1:18988/control");
                        json ext_data = {
                            {"action", "switch_channel"},
                            {"index", slot_idx}
                        };
                        http_ext.header("Content-Type", "application/json")
                                .header("X-OrcaCubic-Token", anycubic_lan_bridge_token())
                                .set_post_body(ext_data.dump())
                                .timeout_connect(1)
                                .timeout_max(3)
                                .perform_sync();

                        std::this_thread::sleep_for(std::chrono::seconds(2));

                        const auto start_time = std::chrono::steady_clock::now();
                        const auto timeout = std::chrono::seconds(90);
                        int last_reported_feed_status = -1;
                        while (std::chrono::steady_clock::now() - start_time < timeout) {
                            bool cancel = false;
                            Http::Progress dummy_progress(0, 0, 0, 0, "");
                            progress_fn(std::move(dummy_progress), cancel);
                            if (cancel) {
                                if (!temp_modified_file.empty()) {
                                    boost::system::error_code ec;
                                    fs::remove(temp_modified_file, ec);
                                }
                                return false;
                            }

                            try {
                                auto req = Http::get("http://127.0.0.1:18988/status");
                                req.header("X-OrcaCubic-Token", anycubic_lan_bridge_token())
                                   .timeout_connect(1)
                                   .timeout_max(2)
                                   .on_complete([&](std::string body, unsigned status) {
                                       if (status == 200) {
                                           try {
                                               json j = json::parse(body);
                                               int curr_ch = j.value("channel_index", -1);
                                               int ch_status = j.value("channel_status", -1);

                                               int feed_cur_status = 0;
                                               if (j.contains("feed_status") && j["feed_status"].is_object()) {
                                                   feed_cur_status = j["feed_status"].value("current_status", 0);
                                               }

                                               std::string printer_state = "free";
                                               if (j.contains("state")) {
                                                   if (j["state"].is_string()) {
                                                       printer_state = j["state"].get<std::string>();
                                                   } else if (j["state"].is_number()) {
                                                       int st_num = j["state"].get<int>();
                                                       if (st_num == 0) printer_state = "free";
                                                       else if (st_num == 2) printer_state = "printing";
                                                       else if (st_num == 3) printer_state = "paused";
                                                       else printer_state = std::to_string(st_num);
                                                   }
                                               }
                                               boost::to_lower(printer_state);

                                               bool is_loading_in_progress = (feed_cur_status >= 1 && feed_cur_status <= 3)
                                                                          || (ch_status == 3)
                                                                          || (printer_state == "feeding" || printer_state == "loading");

                                               bool is_idle_or_ready = (printer_state == "free" || printer_state == "ready"
                                                                     || printer_state == "idle" || printer_state == "standby"
                                                                     || printer_state == "finish" || printer_state == "completed"
                                                                     || printer_state == "stop" || printer_state == "stopped");

                                               if (feed_cur_status != last_reported_feed_status) {
                                                   last_reported_feed_status = feed_cur_status;
                                                   if (feed_cur_status == 1) {
                                                       info_fn("AnycubicLink", GUI::from_u8((boost::format(_utf8(L("Preheating nozzle for filament slot %1%..."))) % (slot_idx + 1)).str()));
                                                   } else if (feed_cur_status == 2) {
                                                       info_fn("AnycubicLink", GUI::from_u8(_utf8(L("Retracting filament..."))));
                                                   } else if (feed_cur_status == 3) {
                                                       info_fn("AnycubicLink", GUI::from_u8((boost::format(_utf8(L("Feeding filament slot %1% into extruder..."))) % (slot_idx + 1)).str()));
                                                   }
                                               }

                                               if (curr_ch == slot_idx && ch_status == 0 && !is_loading_in_progress && is_idle_or_ready) {
                                                   channel_confirmed = true;
                                               }
                                           } catch (...) {}
                                       }
                                   })
                                   .perform_sync();
                            } catch (...) {}

                            if (channel_confirmed) {
                                BOOST_LOG_TRIVIAL(info) << "[AnycubicLink] Hardware confirmed extruder channel engaged to " << slot_idx << " in "
                                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_time).count() << "ms";
                                break;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        }

                        if (!channel_confirmed) {
                            BOOST_LOG_TRIVIAL(warning) << "[AnycubicLink] Filament pre-engagement timed out for slot " << slot_idx;
                        }
                    }
                }
            } catch (...) {}

            if (!channel_confirmed) {
                if (!temp_modified_file.empty()) {
                    boost::system::error_code ec;
                    fs::remove(temp_modified_file, ec);
                }
                error_fn(GUI::from_u8(_utf8(L("Filament pre-engagement failed or timed out. Print was not started."))));
                return false;
            }
        }

        info_fn("AnycubicLink", GUI::from_u8((boost::format(_utf8(L("File uploaded. Triggering print on %1%..."))) % m_device_name).str()));
        wxString start_err;
        if (!start_print(start_err, upload_filename, upload_data, upload_file_path)) {
            if (!temp_modified_file.empty()) {
                boost::system::error_code ec;
                fs::remove(temp_modified_file, ec);
            }
            error_fn(GUI::from_u8((boost::format(_utf8(L("File uploaded, but failed to start print: %1%"))) % start_err.ToUTF8().data()).str()));
            return false;
        }
        info_fn("AnycubicLink", GUI::from_u8((boost::format(_utf8(L("Print started successfully on %1%."))) % m_device_name).str()));
    }

    if (!temp_modified_file.empty()) {
        boost::system::error_code ec;
        fs::remove(temp_modified_file, ec);
    }

    return true;
}

bool AnycubicLink::fetch_material_slots(std::vector<AnycubicMaterialSlot>& slots, wxString& msg, int bridge_port) const
{
    slots.clear();
    bool success = false;
    std::string response_body;
    auto http = Http::get("http://127.0.0.1:" + std::to_string(bridge_port) + "/status");
    http.header("X-OrcaCubic-Token", anycubic_lan_bridge_token())
        .timeout_connect(1)
        .timeout_max(3)
        .on_complete([&](std::string body, unsigned status) {
            if (status == 200) {
                success = true;
                response_body = std::move(body);
            }
        })
        .on_error([&](std::string, std::string error, unsigned) {
            msg = GUI::from_u8(error);
        })
        .perform_sync();

    if (!success) {
        if (msg.empty())
            msg = _(L("Unable to read ACE Pro material slots from the local LAN bridge."));
        return false;
    }

    const auto payload = json::parse(response_body, nullptr, false, true);
    if (payload.is_discarded() || payload.value("ip", "") != m_host || !payload.value("connected", false) || !payload.contains("filaments") || !payload["filaments"].is_array()) {
        msg = _(L("The local LAN bridge did not report connected ACE Pro slots or an external spool."));
        return false;
    }

    for (const auto& item : payload["filaments"]) {
        AnycubicMaterialSlot slot;
        slot.slot_id  = item.value("slot", -1);
        slot.box_id   = item.value("box_id", -1);
        slot.box_slot = item.value("box_slot", -1);
        slot.source   = item.value("source", "ace");
        slot.type    = item.value("type", "");
        slot.color   = item.value("color", "#D0D0D0");
        // The daemon reports the active feeder with `loaded`; every reported slot
        // still contains a spool and is valid for mapping.
        slot.loaded  = (slot.slot_id >= 0 || slot.source == "external" || slot.source == "external_mcb") &&
                       item.value("available", true) && !slot.type.empty() && slot.type != "?";
        if (slot.loaded)
            slots.push_back(std::move(slot));
    }

    if (slots.empty()) {
        msg = _(L("No usable ACE Pro material slots or external spool were reported."));
    }
    return true;
}

} // namespace Slic3r
