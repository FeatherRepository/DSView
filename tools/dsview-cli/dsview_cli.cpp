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
    std::string raw_output;
    std::string resource_dir;
    std::vector<int> channels;
    std::vector<std::string> channel_names;
    uint64_t samplerate = 0;
    double duration = 10.0;
    double threshold = 0.0;
    bool demo = false;
};

struct CaptureContext {
    const sr_output *output = NULL;
    FILE *output_file = NULL;
    FILE *log_file = NULL;
    FILE *raw_file = NULL;
    uint64_t packets = 0;
    uint64_t logic_packets = 0;
    uint64_t logic_bytes = 0;
    uint64_t samples = 0;
    uint64_t raw_bytes = 0;
    bool lib_initialized = false;
    bool collecting = false;
    unsigned int logic_channels = 0;
    unsigned int packed_unitsize = 0;
    std::string output_path;
    std::string log_path;
    std::string raw_path;
    std::vector<uint8_t> repack_buf;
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
        << "  --channel-names <list> Comma-separated names for the enabled channels\n"
        << "  --threshold <volts>     Input threshold in volts (device default 1.0)\n"
        << "  --output <file>        Output .vcd, .csv or .srzip (required)\n"
        << "  --log-output <file>    Optional packet/raw-hex log\n"
        << "  --raw-output <file>    Optional raw logic sample stream\n"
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

bool parse_names(const std::string &text, std::vector<std::string> &names)
{
    size_t begin = 0;
    while (begin <= text.size()) {
        size_t end = text.find(',', begin);
        std::string part = text.substr(begin, end == std::string::npos ?
                                      std::string::npos : end - begin);
        if (part.empty())
            return false;
        names.push_back(part);
        if (end == std::string::npos)
            break;
        begin = end + 1;
    }
    return !names.empty();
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
        } else if (arg == "--raw-output" && i + 1 < argc) {
            options.raw_output = argv[++i];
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
        } else if (arg == "--channel-names" && i + 1 < argc) {
            if (!parse_names(argv[++i], options.channel_names)) {
                error = "--channel-names expects comma-separated names";
                return false;
            }
        } else if (arg == "--threshold" && i + 1 < argc) {
            if (!parse_double(argv[++i], options.threshold) ||
                options.threshold > 5.0) {
                error = "--threshold must be a positive voltage up to 5.0";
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

/*
 * The DSLogic hardware delivers logic samples as byte planes: the stream is
 * a sequence of frames and every frame holds one 8 byte block per enabled
 * channel. Each block carries 64 consecutive samples of that channel, least
 * significant bit first.
 *
 * The output modules of this library expect the "packed per sample" layout
 * instead: every sample occupies unitsize bytes and the bit of channel c sits
 * in byte c/8, bit c%8 of that sample. This function converts the hardware
 * layout into the packed layout.
 */
bool repack_cross_to_packed(const uint8_t *src, uint64_t length,
                            unsigned int channels, unsigned int unitsize,
                            std::vector<uint8_t> &out)
{
    if (getenv("DSVIEW_CLI_DEBUG_CHANNELS")) {
        std::fprintf(stderr, "[dbg] repack enter src=%p len=%llu ch=%u us=%u\n",
                     (const void *)src, (unsigned long long)length,
                     channels, unitsize);
    }
    if (!src || channels == 0 || unitsize == 0)
        return false;
    const uint64_t frame_bytes = (uint64_t)channels * 8ULL;
    if (frame_bytes == 0)
        return false;

    const uint64_t frames = length / frame_bytes;
    if (frames == 0)
        return false;

    const uint64_t samples = frames * 64ULL;
    out.assign((size_t)(samples * unitsize), 0);

    if (unitsize == 1) {
        /* Up to 8 channels: one byte per sample, one bit per channel. */
        for (uint64_t f = 0; f < frames; ++f) {
            const uint8_t *frame = src + f * frame_bytes;
            uint64_t words[8];
            for (unsigned int c = 0; c < channels; ++c) {
                uint64_t value = 0;
                for (unsigned int b = 0; b < 8; ++b)
                    value |= (uint64_t)frame[c * 8 + b] << (8 * b);
                words[c] = value;
            }
            uint8_t *dst = out.data() + f * 64ULL;
            for (unsigned int j = 0; j < 64; ++j) {
                uint8_t value = 0;
                for (unsigned int c = 0; c < channels; ++c)
                    value |= (uint8_t)(((words[c] >> j) & 1ULL) << c);
                dst[j] = value;
            }
        }
        return true;
    }

    for (uint64_t f = 0; f < frames; ++f) {
        const uint8_t *frame = src + f * frame_bytes;
        for (unsigned int c = 0; c < channels; ++c) {
            const uint8_t *block = frame + c * 8;
            for (unsigned int j = 0; j < 64; ++j) {
                if (!((block[j >> 3] >> (j & 7)) & 1))
                    continue;
                const uint64_t s = f * 64ULL + j;
                out[(size_t)(s * unitsize + (c >> 3))] |= (uint8_t)(1u << (c & 7));
            }
        }
    }
    return true;
}

void receive_packet(const sr_dev_inst *, const sr_datafeed_packet *packet)
{
    if (!g_capture || !packet)
        return;

    CaptureContext &ctx = *g_capture;
    ++ctx.packets;

    sr_datafeed_packet local = *packet;
    sr_datafeed_logic packed;
    const sr_datafeed_logic *logic = NULL;

    if (packet->type == SR_DF_LOGIC && packet->payload) {
        logic = static_cast<const sr_datafeed_logic *>(packet->payload);
        if (ctx.raw_file && logic->data && logic->length) {
            std::fwrite(logic->data, 1, (size_t)logic->length, ctx.raw_file);
            ctx.raw_bytes += logic->length;
        }
        /*
         * A unitsize of 0 marks the byte plane layout of the hardware
         * driver; it has to be re-packed before the output modules can
         * consume it.
         */
        if (logic->format == LA_CROSS_DATA && logic->unitsize == 0 &&
            ctx.packed_unitsize > 0) {
            bool ok = false;
            try {
                ok = repack_cross_to_packed(static_cast<const uint8_t *>(logic->data),
                                            logic->length, ctx.logic_channels,
                                            ctx.packed_unitsize, ctx.repack_buf);
            } catch (const std::exception &e) {
                std::fprintf(stderr, "[dbg] repack threw: %s\n", e.what());
            }
            if (ok) {
                packed = *logic;
                packed.data = ctx.repack_buf.data();
                packed.length = ctx.repack_buf.size();
                packed.unitsize = (uint16_t)ctx.packed_unitsize;
                local.payload = &packed;
                logic = &packed;
            }
            if (getenv("DSVIEW_CLI_DEBUG_CHANNELS")) {
                std::fprintf(stderr, "[dbg] repack ok=%d packed_len=%llu packed_us=%u\n",
                             ok ? 1 : 0, (unsigned long long)ctx.repack_buf.size(),
                             (unsigned)ctx.packed_unitsize);
            }
        }
    }

    if (ctx.log_file) {
        std::fprintf(ctx.log_file, "packet=%llu type=%s",
                     static_cast<unsigned long long>(ctx.packets),
                     packet_type_name(packet->type).c_str());
        if (local.type == SR_DF_LOGIC && logic) {
            const sr_datafeed_logic *lp = static_cast<const sr_datafeed_logic *>(local.payload);
            std::fprintf(ctx.log_file,
                         " index=%u order=%u format=%d unitsize=%u length=%llu data_error=%u",
                         static_cast<unsigned>(lp->index),
                         static_cast<unsigned>(lp->order),
                         lp->format,
                         static_cast<unsigned>(lp->unitsize),
                         static_cast<unsigned long long>(lp->length),
                         static_cast<unsigned>(lp->data_error));
            if (lp->data && lp->length) {
                const uint8_t *data = static_cast<const uint8_t *>(lp->data);
                uint64_t dumped = lp->length < 512 ? lp->length : 512;
                std::fprintf(ctx.log_file, " hex=%llu", static_cast<unsigned long long>(dumped));
                for (uint64_t i = 0; i < dumped; ++i)
                    std::fprintf(ctx.log_file, "%02X", data[i]);
                if (dumped < lp->length)
                    std::fprintf(ctx.log_file, "...");
            }
        } else {
            std::fprintf(ctx.log_file, " payload=%p", packet->payload);
        }
        std::fputc('\n', ctx.log_file);
        std::fflush(ctx.log_file);
    }

    if (local.type == SR_DF_LOGIC && local.payload) {
        const sr_datafeed_logic *lp = static_cast<const sr_datafeed_logic *>(local.payload);
        ++ctx.logic_packets;
        ctx.logic_bytes += lp->length;
        if (lp->unitsize)
            ctx.samples += lp->length / lp->unitsize;
    }

    if (ctx.output) {
        GString *out = NULL;
        int result = sr_output_send(ctx.output, &local, &out);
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
    if (ctx.raw_file) {
        std::fclose(ctx.raw_file);
        ctx.raw_file = NULL;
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

    /* Name the enabled channels; the names end up in the output header. */
    if (!options.channel_names.empty()) {
        std::vector<int> enabled;
        const GSList *channels = ds_get_actived_device_channels();
        for (const GSList *l = channels; l; l = l->next) {
            const sr_channel *channel = static_cast<const sr_channel *>(l->data);
            if (channel->type == SR_CHANNEL_LOGIC && channel->enabled)
                enabled.push_back(channel->index);
        }
        for (size_t i = 0; i < enabled.size() && i < options.channel_names.size(); ++i)
            ds_set_device_channel_name(enabled[i], options.channel_names[i].c_str());
    }

    /* Count the enabled logic channels; they define the packing layout. */
    {
        const GSList *channels = ds_get_actived_device_channels();
        for (const GSList *l = channels; l; l = l->next) {
            const sr_channel *channel = static_cast<const sr_channel *>(l->data);
            if (channel->type == SR_CHANNEL_LOGIC && channel->enabled)
                ctx.logic_channels++;
        }
    }
    ctx.packed_unitsize = (ctx.logic_channels + 7) / 8;

    if (getenv("DSVIEW_CLI_DEBUG_CHANNELS")) {
        std::fprintf(stderr, "[dbg] logic channels=%u packed_unitsize=%u\n",
                     ctx.logic_channels, ctx.packed_unitsize);
    }

    const uint64_t samplerate = options.samplerate ? options.samplerate :
                                (options.demo ? 1000000ULL : 100000000ULL);
    GVariant *value = g_variant_new_uint64(samplerate);
    result = ds_set_actived_device_config(NULL, NULL, SR_CONF_SAMPLERATE, value);
    if (result != SR_OK) {
        cleanup_capture(ctx);
        return fail(ctx, "failed to set samplerate: " + std::to_string(result));
    }

    if (options.threshold > 0.0) {
        GVariant *vth = g_variant_new_double(options.threshold);
        result = ds_set_actived_device_config(NULL, NULL, SR_CONF_VTH, vth);
        if (result != SR_OK) {
            cleanup_capture(ctx);
            return fail(ctx, "failed to set threshold: " + std::to_string(result));
        }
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
        (!options.log_output.empty() && !make_parent_directories(options.log_output)) ||
        (!options.raw_output.empty() && !make_parent_directories(options.raw_output))) {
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
    if (!options.raw_output.empty()) {
        ctx.raw_file = std::fopen(options.raw_output.c_str(), "wb");
        if (!ctx.raw_file) {
            cleanup_capture(ctx);
            return fail(ctx, "failed to open raw file: " + options.raw_output);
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
    if (!options.raw_output.empty())
        json << ",\"raw_output\":\"" << json_escape(options.raw_output)
             << "\",\"raw_bytes\":" << ctx.raw_bytes;
    json << ",\"channels\":" << ctx.logic_channels;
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
