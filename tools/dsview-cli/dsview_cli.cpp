#include <libsigrok.h>

extern "C" {
const struct sr_output *sr_output_new(const struct sr_output_module *omod,
                                      GHashTable *options,
                                      const struct sr_dev_inst *sdi);
int sr_output_send(const struct sr_output *o,
                   const struct sr_datafeed_packet *packet, GString **out);
int sr_output_free(const struct sr_output *o);
const struct sr_output_module *sr_output_find(char *id);
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace {

std::atomic<bool> g_stop_requested(false);

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD event)
{
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) {
        g_stop_requested.store(true);
        return TRUE;
    }
    return FALSE;
}
#else
void console_ctrl_handler(int)
{
    g_stop_requested.store(true);
}
#endif

struct Options {
    std::string command;
    std::string serial;
    std::string output;
    std::string log_output;
    std::string resource_dir;
    std::vector<int> channels;
    uint64_t samplerate = 0;
    double duration = 10.0;
    bool demo = false;
};

struct CaptureContext {
    const sr_output *output = NULL;
    FILE *output_file = NULL;
    FILE *log_file = NULL;
    uint64_t packets = 0;
    uint64_t logic_packets = 0;
    uint64_t logic_bytes = 0;
    uint64_t samples = 0;
    bool lib_initialized = false;
    bool collecting = false;
    std::string output_path;
    std::string log_path;
};

CaptureContext *g_capture = NULL;

std::string lower_copy(const std::string &value)
{
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return result;
}

std::string app_data_dir(const Options &options)
{
    const char *override_dir = std::getenv("DSVIEW_USER_DATA_DIR");
    if (override_dir && *override_dir)
        return override_dir;

    std::string directory = options.resource_dir;
    while (!directory.empty() &&
           (directory.back() == '/' || directory.back() == '\\'))
        directory.pop_back();
    if (directory.size() >= 4) {
        std::string suffix = lower_copy(directory.substr(directory.size() - 4));
        if (suffix == "/res" || suffix == "\\res")
            return directory.substr(0, directory.size() - 4);
    }
    return directory;
}

std::string json_escape(const std::string &value)
{
    std::ostringstream out;
    for (char c : value) {
        switch (c) {
        case '\\': out << "\\\\"; break;
        case '"': out << "\\\""; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                    << static_cast<int>(static_cast<unsigned char>(c)) << std::dec;
            } else {
                out << c;
            }
        }
    }
    return out.str();
}

void usage(const char *program)
{
    std::cout
        << "DSView CLI: enumerate devices and export timed logic captures\n\n"
        << "Usage:\n"
        << "  " << program << " list [--demo]\n"
        << "  " << program << " capture [options]\n\n"
        << "Capture options:\n"
        << "  --demo                 Use the built-in Demo Device\n"
        << "  --serial <text>        Match a device name (case-insensitive substring)\n"
        << "  --samplerate <Hz>      Sample rate; default 100000000 (1000000 in demo)\n"
        << "  --duration <seconds>   Capture duration, default 10\n"
        << "  --channels <list>      Comma-separated logic channel indices\n"
        << "  --output <file>        Output .vcd, .csv or .srzip (required)\n"
        << "  --log-output <file>    Optional packet/raw-hex log\n"
        << "  --resource-dir <dir>   Firmware/resource directory\n\n"
        << "Examples:\n"
        << "  " << program << " list --demo\n"
        << "  " << program << " capture --demo --duration 1 --output captures/demo.vcd --log-output captures/demo.log\n"
        << "  " << program << " capture --serial DSLogic --samplerate 100000000 --duration 10 --output captures/i2s.vcd\n";
}

bool parse_u64(const std::string &text, uint64_t &value)
{
    if (text.empty())
        return false;
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = std::strtoull(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != '\0')
        return false;
    value = static_cast<uint64_t>(parsed);
    return true;
}

bool parse_double(const std::string &text, double &value)
{
    if (text.empty())
        return false;
    char *end = NULL;
    errno = 0;
    double parsed = std::strtod(text.c_str(), &end);
    if (errno != 0 || end == text.c_str() || *end != '\0' || parsed <= 0.0)
        return false;
    value = parsed;
    return true;
}

bool parse_channels(const std::string &text, std::vector<int> &channels)
{
    size_t begin = 0;
    while (begin <= text.size()) {
        size_t end = text.find(',', begin);
        std::string part = text.substr(begin, end == std::string::npos ?
                                      std::string::npos : end - begin);
        uint64_t channel = 0;
        if (part.empty() || !parse_u64(part, channel) || channel > 255)
            return false;
        channels.push_back(static_cast<int>(channel));
        if (end == std::string::npos)
            break;
        begin = end + 1;
    }
    return !channels.empty();
}

bool parse_args(int argc, char **argv, Options &options, std::string &error)
{
    if (argc < 2) {
        error = "missing command: list or capture";
        return false;
    }
    options.command = argv[1];
    if (options.command != "list" && options.command != "capture") {
        error = "unknown command: " + options.command;
        return false;
    }
    const char *resource_env = std::getenv("DSVIEW_RESOURCE_DIR");
    options.resource_dir = resource_env ? resource_env : "DSView/res";

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--demo") {
            options.demo = true;
        } else if (arg == "--serial" && i + 1 < argc) {
            options.serial = argv[++i];
        } else if (arg == "--output" && i + 1 < argc) {
            options.output = argv[++i];
        } else if (arg == "--log-output" && i + 1 < argc) {
            options.log_output = argv[++i];
        } else if (arg == "--resource-dir" && i + 1 < argc) {
            options.resource_dir = argv[++i];
        } else if (arg == "--samplerate" && i + 1 < argc) {
            if (!parse_u64(argv[++i], options.samplerate) || options.samplerate == 0) {
                error = "--samplerate must be a positive integer";
                return false;
            }
        } else if (arg == "--duration" && i + 1 < argc) {
            if (!parse_double(argv[++i], options.duration)) {
                error = "--duration must be a positive number";
                return false;
            }
        } else if (arg == "--channels" && i + 1 < argc) {
            if (!parse_channels(argv[++i], options.channels)) {
                error = "--channels expects comma-separated channel indices";
                return false;
            }
        } else {
            error = "unknown or incomplete option: " + arg;
            return false;
        }
    }
    if (options.command == "capture" && options.output.empty()) {
        error = "capture requires --output <file>";
        return false;
    }
    return true;
}

bool make_one_directory(const std::string &directory)
{
    if (directory.empty())
        return true;
#ifdef _WIN32
    if (_mkdir(directory.c_str()) != 0 && errno != EEXIST)
#else
    if (mkdir(directory.c_str(), 0777) != 0 && errno != EEXIST)
#endif
        return false;
    return true;
}

bool make_parent_directories(const std::string &path)
{
    if (path.empty())
        return true;
    size_t pos = path.find_last_of("/\\");
    if (pos == std::string::npos)
        return true;
    std::string directory = path.substr(0, pos);
    if (directory.empty())
        return true;

    size_t begin = 0;
#ifdef _WIN32
    if (directory.size() >= 2 && directory[1] == ':')
        begin = 2;
#else
    if (directory.front() == '/')
        begin = 1;
#endif
    for (size_t i = begin; i < directory.size(); ++i) {
        if (directory[i] != '/' && directory[i] != '\\')
            continue;
        std::string component = directory.substr(0, i);
        if (component.empty() ||
#ifdef _WIN32
            (component.size() == 2 && component[1] == ':') ||
#endif
            (component.size() == 1 && (component[0] == '/' || component[0] == '\\')))
            continue;
        if (!make_one_directory(component))
            return false;
    }
    return make_one_directory(directory);
}

std::string extension_lower(const std::string &path)
{
    size_t dot = path.find_last_of('.');
    return dot == std::string::npos ? std::string() : lower_copy(path.substr(dot + 1));
}

std::string packet_type_name(uint16_t type)
{
    switch (type) {
    case SR_DF_HEADER: return "HEADER";
    case SR_DF_END: return "END";
    case SR_DF_META: return "META";
    case SR_DF_TRIGGER: return "TRIGGER";
    case SR_DF_LOGIC: return "LOGIC";
    case SR_DF_DSO: return "DSO";
    case SR_DF_ANALOG: return "ANALOG";
    case SR_DF_FRAME_BEGIN: return "FRAME_BEGIN";
    case SR_DF_FRAME_END: return "FRAME_END";
    case SR_DF_OVERFLOW: return "OVERFLOW";
    default: return "UNKNOWN";
    }
}

void receive_packet(const sr_dev_inst *, const sr_datafeed_packet *packet)
{
    if (!g_capture || !packet)
        return;

    CaptureContext &ctx = *g_capture;
    ++ctx.packets;

    if (ctx.log_file) {
        std::fprintf(ctx.log_file, "packet=%llu type=%s",
                     static_cast<unsigned long long>(ctx.packets),
                     packet_type_name(packet->type).c_str());
        if (packet->type == SR_DF_LOGIC && packet->payload) {
            const sr_datafeed_logic *logic =
                static_cast<const sr_datafeed_logic *>(packet->payload);
            std::fprintf(ctx.log_file,
                         " index=%u order=%u unitsize=%u length=%llu data_error=%u\n",
                         static_cast<unsigned>(logic->index),
                         static_cast<unsigned>(logic->order),
                         static_cast<unsigned>(logic->unitsize),
                         static_cast<unsigned long long>(logic->length),
                         static_cast<unsigned>(logic->data_error));
            if (logic->data && logic->length) {
                const uint8_t *data = static_cast<const uint8_t *>(logic->data);
                for (uint64_t i = 0; i < logic->length; ++i)
                    std::fprintf(ctx.log_file, "%02X", data[i]);
                std::fputc('\n', ctx.log_file);
            }
        } else {
            std::fputc('\n', ctx.log_file);
        }
        std::fflush(ctx.log_file);
    }

    if (packet->type == SR_DF_LOGIC && packet->payload) {
        const sr_datafeed_logic *logic =
            static_cast<const sr_datafeed_logic *>(packet->payload);
        ++ctx.logic_packets;
        ctx.logic_bytes += logic->length;
        if (logic->unitsize)
            ctx.samples += logic->length / logic->unitsize;
    }

    if (ctx.output) {
        GString *out = NULL;
        int result = sr_output_send(ctx.output, packet, &out);
        if (result != SR_OK)
            return;
        if (out && ctx.output_file) {
            std::fwrite(out->str, 1, out->len, ctx.output_file);
            std::fflush(ctx.output_file);
        }
        if (out)
            g_string_free(out, TRUE);
    }
}

int fail(CaptureContext &ctx, const std::string &message)
{
    std::cerr << "{\"error\":\"" << json_escape(message) << "\"}\n";
    return 1;
}

void cleanup_capture(CaptureContext &ctx)
{
    if (ctx.collecting && ds_is_collecting()) {
        ds_stop_collect();
        ctx.collecting = false;
    }
    if (ctx.output) {
        CaptureContext *previous_capture = g_capture;
        g_capture = &ctx;
        sr_datafeed_packet end_packet;
        end_packet.type = SR_DF_END;
        end_packet.status = 0;
        end_packet.payload = NULL;
        end_packet.bExportOriginalData = 0;
        receive_packet(NULL, &end_packet);
        g_capture = previous_capture;
        sr_output_free(ctx.output);
        ctx.output = NULL;
    }
    if (ctx.output_file) {
        std::fclose(ctx.output_file);
        ctx.output_file = NULL;
    }
    if (ctx.log_file) {
        std::fclose(ctx.log_file);
        ctx.log_file = NULL;
    }
    if (ctx.lib_initialized) {
        ds_set_datafeed_callback(NULL);
        ds_lib_exit();
        ctx.lib_initialized = false;
    }
}

int run_list(const Options &options)
{
    CaptureContext ctx;
    int result = ds_lib_init();
    if (result != SR_OK)
        return fail(ctx, "ds_lib_init failed: " + std::to_string(result));
    ctx.lib_initialized = true;
    ds_log_level(XLOG_LEVEL_WARN);
    ds_set_firmware_resource_dir(options.resource_dir.c_str());
    ds_set_user_data_dir(app_data_dir(options).c_str());

    ds_device_base_info *devices = NULL;
    int count = 0;
    result = ds_get_device_list(&devices, &count);
    if (result != SR_OK) {
        cleanup_capture(ctx);
        return fail(ctx, "ds_get_device_list failed: " + std::to_string(result));
    }

    std::ostringstream json;
    json << "{\"devices\":[";
    int emitted = 0;
    for (int i = 0; i < count; ++i) {
        bool is_demo = lower_copy(devices[i].name).find("demo") != std::string::npos;
        if (options.demo && !is_demo)
            continue;
        if (emitted++)
            json << ',';
        json << "{\"index\":" << i
             << ",\"name\":\"" << json_escape(devices[i].name)
             << "\",\"handle\":" << devices[i].handle
             << ",\"demo\":" << (is_demo ? "true" : "false") << '}';
    }
    json << "],\"count\":" << emitted << "}\n";
    std::cout << json.str();

    if (devices)
        g_free(devices);
    cleanup_capture(ctx);
    return 0;
}

bool select_device(const Options &options, ds_device_handle &selected, std::string &selected_name)
{
    ds_device_base_info *devices = NULL;
    int count = 0;
    if (ds_get_device_list(&devices, &count) != SR_OK)
        return false;

    int first_hardware = -1;
    int hardware_count = 0;
    for (int i = 0; i < count; ++i) {
        std::string name = lower_copy(devices[i].name);
        bool is_demo = name.find("demo") != std::string::npos;
        if (!is_demo) {
            if (first_hardware < 0)
                first_hardware = i;
            ++hardware_count;
        }
        if (options.demo && !is_demo)
            continue;
        if (!options.serial.empty() && name.find(lower_copy(options.serial)) == std::string::npos)
            continue;
        selected = devices[i].handle;
        selected_name = devices[i].name;
        g_free(devices);
        return true;
    }

    if (options.serial.empty() && !options.demo && hardware_count == 1) {
        selected = devices[first_hardware].handle;
        selected_name = devices[first_hardware].name;
        g_free(devices);
        return true;
    }

    if (options.serial.empty() && options.demo) {
        for (int i = 0; i < count; ++i) {
            if (lower_copy(devices[i].name).find("demo") != std::string::npos) {
                selected = devices[i].handle;
                selected_name = devices[i].name;
                g_free(devices);
                return true;
            }
        }
    }

    g_free(devices);
    return false;
}

int run_capture(const Options &options)
{
    CaptureContext ctx;
    int result = ds_lib_init();
    if (result != SR_OK)
        return fail(ctx, "ds_lib_init failed: " + std::to_string(result));
    ctx.lib_initialized = true;
    ds_log_level(XLOG_LEVEL_WARN);
    ds_set_firmware_resource_dir(options.resource_dir.c_str());
    ds_set_user_data_dir(app_data_dir(options).c_str());

    ds_device_handle handle = NULL_HANDLE;
    std::string device_name;
    if (!select_device(options, handle, device_name)) {
        cleanup_capture(ctx);
        return fail(ctx, "no matching device; run list and select --serial");
    }

    result = ds_active_device(handle);
    if (result != SR_OK) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to activate " + device_name + ": " + std::to_string(result));
    }

    if (options.channels.empty()) {
        const GSList *channels = ds_get_actived_device_channels();
        for (const GSList *l = channels; l; l = l->next) {
            const sr_channel *channel = static_cast<const sr_channel *>(l->data);
            if (channel->type == SR_CHANNEL_LOGIC)
                ds_enable_device_channel_index(channel->index, TRUE);
        }
    } else {
        const GSList *channels = ds_get_actived_device_channels();
        for (const GSList *l = channels; l; l = l->next) {
            const sr_channel *channel = static_cast<const sr_channel *>(l->data);
            if (channel->type == SR_CHANNEL_LOGIC)
                ds_enable_device_channel_index(channel->index, FALSE);
        }
        for (int channel : options.channels)
            ds_enable_device_channel_index(channel, TRUE);
    }

    const uint64_t samplerate = options.samplerate ? options.samplerate :
                                (options.demo ? 1000000ULL : 100000000ULL);
    GVariant *value = g_variant_new_uint64(samplerate);
    result = ds_set_actived_device_config(NULL, NULL, SR_CONF_SAMPLERATE, value);
    if (result != SR_OK) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to set samplerate: " + std::to_string(result));
    }

    const uint64_t limit_samples = static_cast<uint64_t>(options.duration * samplerate);
    if (limit_samples == 0) {
        cleanup_capture(ctx);
        return fail(ctx, "duration produces zero samples");
    }
    value = g_variant_new_uint64(limit_samples);
    result = ds_set_actived_device_config(NULL, NULL, SR_CONF_LIMIT_SAMPLES, value);
    if (result != SR_OK) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to set sample limit: " + std::to_string(result));
    }

    if (!make_parent_directories(options.output) ||
        (!options.log_output.empty() && !make_parent_directories(options.log_output))) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to create output directories");
    }

    const std::string format = extension_lower(options.output);
    const char *module_id = format == "csv" ? "csv" :
                            (format == "srzip" ? "srzip" : "vcd");
    const sr_output_module *module = sr_output_find(const_cast<char *>(module_id));
    if (!module) {
        cleanup_capture(ctx);
        return fail(ctx, "output module not found: " + std::string(module_id));
    }

    ds_device_full_info info;
    result = ds_get_actived_device_info(&info);
    if (result != SR_OK || !info.di) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to query active device: " + std::to_string(result));
    }
    ctx.output = sr_output_new(module, NULL, info.di);
    if (!ctx.output) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to create output module");
    }
    ctx.output_path = options.output;
    ctx.log_path = options.log_output;
    ctx.output_file = std::fopen(options.output.c_str(), "wb");
    if (!ctx.output_file) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to open output file: " + options.output);
    }
    if (!options.log_output.empty()) {
        ctx.log_file = std::fopen(options.log_output.c_str(), "wb");
        if (!ctx.log_file) {
            cleanup_capture(ctx);
            return fail(ctx, "failed to open log file: " + options.log_output);
        }
    }

    g_capture = &ctx;
    ds_set_datafeed_callback(receive_packet);
    result = ds_start_collect();
    if (result != SR_OK) {
        g_capture = NULL;
        cleanup_capture(ctx);
        return fail(ctx, "failed to start capture: " + std::to_string(result));
    }
    ctx.collecting = true;

#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    std::signal(SIGINT, console_ctrl_handler);
#endif

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(static_cast<long long>(options.duration * 1000.0));
    while (!g_stop_requested.load() && std::chrono::steady_clock::now() < deadline) {
        if (!ds_is_collecting())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (ds_is_collecting())
        ds_stop_collect();
    ctx.collecting = false;
    g_capture = NULL;

#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
#endif

    cleanup_capture(ctx);

    uint64_t output_bytes = 0;
    FILE *output_size_file = std::fopen(options.output.c_str(), "rb");
    if (output_size_file) {
        std::fseek(output_size_file, 0, SEEK_END);
        output_bytes = static_cast<uint64_t>(std::ftell(output_size_file));
        std::fclose(output_size_file);
    }
    uint64_t log_bytes = 0;
    if (!options.log_output.empty()) {
        FILE *log_size_file = std::fopen(options.log_output.c_str(), "rb");
        if (log_size_file) {
            std::fseek(log_size_file, 0, SEEK_END);
            log_bytes = static_cast<uint64_t>(std::ftell(log_size_file));
            std::fclose(log_size_file);
        }
    }

    std::ostringstream json;
    json << "{\"device\":\"" << json_escape(device_name)
         << "\",\"samplerate\":" << samplerate
         << ",\"samples\":" << ctx.samples
         << ",\"packets\":" << ctx.packets
         << ",\"logic_packets\":" << ctx.logic_packets
         << ",\"logic_bytes\":" << ctx.logic_bytes
         << ",\"output\":\"" << json_escape(options.output)
         << "\",\"output_bytes\":" << output_bytes;
    if (!options.log_output.empty())
        json << ",\"log_output\":\"" << json_escape(options.log_output)
             << "\",\"log_bytes\":" << log_bytes;
    json << ",\"interrupted\":" << (g_stop_requested.load() ? "true" : "false") << "}\n";
    std::cout << json.str();
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    Options options;
    std::string error;
    if (!parse_args(argc, argv, options, error)) {
        usage(argv[0]);
        std::cerr << "{\"error\":\"" << json_escape(error) << "\"}\n";
        return 1;
    }
    if (options.command == "list")
        return run_list(options);
    return run_capture(options);
}
