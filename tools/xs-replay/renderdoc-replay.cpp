#include "renderdoc_replay.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

extern "C" void renderdoc__replay__marker() {}

static void report(const char *operation, ResultDetails result)
{
    std::fprintf(stderr, "%s (%u): %s\n", operation, unsigned(result.code),
            result.internal_msg ? result.internal_msg->c_str() : "no message");
}

static const ActionDescription *last_present(const rdcarray<ActionDescription> &actions)
{
    for (size_t i = actions.size(); i-- > 0;)
    {
        const auto &action = actions[i];
        if (const auto *child = last_present(action.children))
            return child;
        if ((action.flags & ActionFlags::Present) != ActionFlags::NoFlags && action.copyDestination != ResourceId())
            return &action;
    }
    return nullptr;
}

static bool read_module(const char *path, bytebuf &bytes)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 20 || size > 128 * 1024 * 1024 || static_cast<size_t>(size) % sizeof(uint32_t))
        return false;
    bytes.resize(static_cast<size_t>(size));
    return bool(file.seekg(0).read(reinterpret_cast<char *>(bytes.data()), size))
            && !std::memcmp(bytes.data(), "\x03\x02\x23\x07", 4);
}

static bool replace_module(IReplayController *controller, const char *before, const char *after)
{
    bytebuf original, candidate;
    if (!read_module(before, original) || !read_module(after, candidate))
    {
        std::fprintf(stderr, "Could not read the shader modules\n");
        return false;
    }
    unsigned int replaced = 0;
    for (const auto &resource : controller->GetResources())
    {
        if (resource.type != ResourceType::Shader)
            continue;
        const auto entries = controller->GetShaderEntryPoints(resource.resourceId);
        if (entries.size() != 1)
            continue;
        const auto &entry = entries[0];
        const auto *shader = controller->GetShader(ResourceId(), resource.resourceId, entry);
        if (!shader || shader->encoding != ShaderEncoding::SPIRV || shader->rawBytes.size() != original.size()
                || std::memcmp(shader->rawBytes.data(), original.data(), original.size()))
            continue;
        auto validate = controller->BuildTargetShader(entry.name, ShaderEncoding::SPIRV, candidate, {}, entry.stage);
        if (validate.first == ResourceId())
        {
            std::fprintf(stderr, "Could not build replacement: %s\n", validate.second.c_str());
            return false;
        }
        controller->ReplaceResource(resource.resourceId, validate.first);
        ++replaced;
    }
    std::printf("Replaced %u matching shader resources\n", replaced);
    return replaced != 0;
}

static bool has_event(const rdcarray<ActionDescription> &actions, uint32_t event)
{
    for (const auto &action : actions)
        if (action.eventId == event || has_event(action.children, event))
            return true;
    return false;
}

static const char *write_usage(ResourceUsage usage)
{
    if (usage >= ResourceUsage::VS_RWResource && usage <= ResourceUsage::All_RWResource)
        return "storage";
    switch (usage)
    {
        case ResourceUsage::ColorTarget: return "color";
        case ResourceUsage::DepthStencilTarget: return "depth-stencil";
        case ResourceUsage::Copy:
        case ResourceUsage::CopyDst: return "copy";
        case ResourceUsage::Resolve:
        case ResourceUsage::ResolveDst: return "resolve";
        case ResourceUsage::Clear: return "clear";
        default: return nullptr;
    }
}

static void inventory(IReplayController *controller)
{
    std::map<ResourceId, rdcstr> names;
    for (const auto &resource : controller->GetResources())
        names.emplace(resource.resourceId, resource.name);
    std::puts("texture\twidth\theight\tformat\tname\twrite events (event:usage)");
    const auto &textures = controller->GetTextures();
    for (size_t i = 0; i < textures.size(); ++i)
    {
        const auto &tex = textures[i];
        const auto name = names.find(tex.resourceId);
        std::printf("%zu\t%u\t%u\t%s\t%s\t", i, tex.width, tex.height, tex.format.Name().c_str(),
                name == names.end() ? "" : name->second.c_str());
        for (const auto &use : controller->GetUsage(tex.resourceId))
            if (const auto *usage = write_usage(use.usage))
                std::printf("%u:%s ", use.eventId, usage);
        std::putchar('\n');
    }
}

static bool has_extension(std::string_view path, std::string_view extension)
{
    return path.size() >= extension.size() && path.substr(path.size() - extension.size()) == extension;
}

static ResultDetails save_texture(IReplayController *controller, ResourceId resource,
        const char *path)
{
    TextureSave config;
    config.resourceId = resource;
    config.destType = has_extension(path, ".exr") ? FileType::EXR : FileType::PNG;
    config.mip = 0;
    return controller->SaveTexture(config, path);
}

static bool write_bytes(const char *path, const bytebuf &bytes)
{
    if (bytes.empty())
    {
        std::fprintf(stderr, "No data for %s\n", path);
        return false;
    }
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    out.close();
    if (!out)
        std::fprintf(stderr, "Could not write %s\n", path);
    return bool(out);
}

struct TextureRequest
{
    uint32_t event, index;
    const char *path;
};

static bool extract_texture(IReplayController *controller, const TextureRequest &request)
{
    const auto [event, index, path] = request;
    const auto &textures = controller->GetTextures();
    if (index >= textures.size() || (event && !has_event(controller->GetRootActions(), event)))
    {
        std::fprintf(stderr, "Unknown texture %u or action event %u\n", index, event);
        return false;
    }
    const auto &tex = textures[index];
    if (event)
        controller->SetFrameEvent(event, true);
    if (has_extension(path, ".raw"))
    {
        const auto bytes = controller->GetTextureData(tex.resourceId, Subresource());
        if (!write_bytes(path, bytes))
            return false;
    }
    else
    {
        const auto status = save_texture(controller, tex.resourceId, path);
        if (!status.OK())
        {
            report("SaveTexture", status);
            return false;
        }
    }
    std::printf("Saved texture %u ", index);
    if (event)
        std::printf("at event %u", event);
    else
        std::printf("after full-frame replay");
    std::printf(" (%u x %u, %s)\n", tex.width, tex.height, tex.format.Name().c_str());
    return true;
}

static bool extract_textures(IReplayController *controller, const std::vector<TextureRequest> &requests)
{
    for (const auto &request : requests)
        if (!extract_texture(controller, request))
            return false;
    return true;
}

using VulkanShaderStage = VKPipe::Shader VKPipe::State::*;

static bool extract_shader(IReplayController *controller, uint32_t event, VulkanShaderStage stage,
        const char *path)
{
    if (!has_event(controller->GetRootActions(), event))
    {
        std::fprintf(stderr, "Unknown action event %u\n", event);
        return false;
    }
    controller->SetFrameEvent(event, true);
    const auto *state = controller->GetVulkanPipelineState();
    const auto *shader = state ? (state->*stage).reflection : nullptr;
    if (!shader || shader->encoding != ShaderEncoding::SPIRV)
    {
        std::fprintf(stderr, "No SPIR-V shader in this stage at event %u\n", event);
        return false;
    }
    return write_bytes(path, shader->rawBytes);
}

static IReplayController *open_capture(const char *capture)
{
    auto *file = RENDERDOC_OpenCaptureFile();
    auto status = file->OpenFile(capture, "rdc", nullptr);
    if (!status.OK())
    {
        report("OpenFile", status);
        file->Shutdown();
        return nullptr;
    }
    auto replay = file->OpenCapture(ReplayOptions());
    file->Shutdown();
    if (!replay.first.OK())
    {
        report("OpenCapture", replay.first);
        return nullptr;
    }
    return replay.second;
}

static bool save_present(IReplayController *controller, const char *path,
        const char *before, const char *after)
{
    if (before && !replace_module(controller, before, after))
        return false;
    const auto *present = last_present(controller->GetRootActions());
    if (!present)
    {
        std::fprintf(stderr, "The capture has no presented image\n");
        return false;
    }
    const auto event = present->eventId;
    /* Opening a capture already renders the frame. Seek only for a shader replacement. */
    if (before)
        controller->SetFrameEvent(event, true);
    const auto status = save_texture(controller, present->copyDestination, path);
    if (!status.OK())
        report("SaveTexture", status);
    else
        std::printf("Saved frame %u presentation at event %u\n",
                controller->GetFrameInfo().frameNumber, event);
    return status.OK();
}

using SetVulkanReplayShaderSubstitution = uint32_t (*)(const void *, size_t, const void *, size_t);

static IReplayController *open_replaced_capture(const char *capture, const bytebuf &original,
        const bytebuf &candidate, SetVulkanReplayShaderSubstitution set)
{
    set(original.data(), original.size(), candidate.data(), candidate.size());
    auto *controller = open_capture(capture);
    const unsigned int matches = set(nullptr, 0, nullptr, 0);
    if (!controller)
        return nullptr;
    std::printf("Replaced %u matching shader resources during capture load\n", matches);
    if (matches)
        return controller;
    controller->Shutdown();
    return nullptr;
}

static bool compare_loaded_presentations(const char *capture, const char *baseline,
        const char *edited, const bytebuf &original, const bytebuf &candidate, SetVulkanReplayShaderSubstitution set)
{
    if (baseline)
    {
        auto *controller = open_capture(capture);
        if (!controller)
            return false;
        const bool ok = save_present(controller, baseline, nullptr, nullptr);
        controller->Shutdown();
        if (!ok)
            return false;
    }

    auto *controller = open_replaced_capture(capture, original, candidate, set);
    if (!controller)
        return false;
    const bool ok = save_present(controller, edited, nullptr, nullptr);
    controller->Shutdown();
    return ok;
}

static bool compare_shader_map(const char *capture, const char *baseline, const char *map, const char *edited)
{
    using SetShaderMap = uint32_t (*)(const char *);
    const auto set = reinterpret_cast<SetShaderMap>(
            dlsym(RTLD_DEFAULT, "RENDERDOC_SetVulkanReplayShaderSubstitutionMap"));
    if (!set)
    {
        std::fprintf(stderr, "Shader map substitution requires the RenderDoc load-time shader patch\n");
        return false;
    }
    auto *controller = open_capture(capture);
    if (!controller)
        return false;
    const bool saved = save_present(controller, baseline, nullptr, nullptr);
    controller->Shutdown();
    if (!saved)
        return false;

    if (!set(map))
    {
        std::fprintf(stderr, "Could not load a non-empty shader map from %s\n", map);
        return false;
    }
    controller = open_capture(capture);
    const uint32_t matches = set(nullptr);
    if (!controller)
        return false;
    std::printf("Replaced %u matching shader resources during capture load\n", matches);
    const bool ok = matches && save_present(controller, edited, nullptr, nullptr);
    controller->Shutdown();
    return ok;
}

template<typename T>
static bool parse_number(std::string_view value, T &number)
{
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, number);
    return parsed.ec == std::errc() && parsed.ptr == end;
}

struct CapturedEvent
{
    APIEvent event;
    uint32_t action;
};

static void collect_events(const rdcarray<ActionDescription> &actions, std::map<uint64_t, bool> &offsets,
        std::map<uint32_t, CapturedEvent> &matches)
{
    for (const auto &action : actions)
    {
        for (const auto &event : action.events)
        {
            const auto offset = offsets.find(event.fileOffset);
            if (offset == offsets.end())
                continue;
            offset->second = true;
            matches.emplace(event.eventId, CapturedEvent{event, action.eventId});
        }
        collect_events(action.children, offsets, matches);
    }
}

static bool print_events(IReplayController *controller, std::map<uint64_t, bool> &offsets)
{
    std::map<uint32_t, CapturedEvent> matches;
    collect_events(controller->GetRootActions(), offsets, matches);
    std::puts("event\taction\tchunk\toffset\tcommand");
    const auto &chunks = controller->GetStructuredFile().chunks;
    for (const auto &[id, match] : matches)
    {
        const auto &[event, action] = match;
        const char *name = event.chunkIndex < chunks.size() ? chunks[event.chunkIndex]->name.c_str() : "";
        std::printf("%u\t%u\t%u\t%llu\t%s\n", id, action, event.chunkIndex,
                static_cast<unsigned long long>(event.fileOffset), name);
    }
    bool ok = !std::ferror(stdout);
    for (const auto &[offset, found] : offsets)
    {
        if (found)
            continue;
        std::fprintf(stderr, "No event at capture offset %llu\n", static_cast<unsigned long long>(offset));
        ok = false;
    }
    return ok;
}

struct WorkAction
{
    const char *kind;
    uint64_t offset;
    std::map<GPUCounter, uint64_t> counts;
    double seconds = -1;
};

static void collect_work(const rdcarray<ActionDescription> &actions, std::map<uint32_t, WorkAction> &work)
{
    for (const auto &action : actions)
    {
        if (!action.children.empty())
        {
            collect_work(action.children, work);
            continue;
        }
        const char *kind;
        if ((action.flags & ActionFlags::MeshDispatch) != ActionFlags::NoFlags)
            kind = "mesh";
        else if ((action.flags & ActionFlags::Dispatch) != ActionFlags::NoFlags)
            kind = "compute";
        else if ((action.flags & ActionFlags::Drawcall) != ActionFlags::NoFlags)
            kind = "draw";
        else
            continue;
        work.emplace(action.eventId, WorkAction{kind, action.events.empty() ? 0 : action.events.back().fileOffset, {}});
    }
}

static bool profile_work(IReplayController *controller, uint32_t passes)
{
    static constexpr GPUCounter fields[] = {GPUCounter::VSInvocations, GPUCounter::MSInvocations,
            GPUCounter::RasterizedPrimitives, GPUCounter::PSInvocations, GPUCounter::SamplesPassed,
            GPUCounter::CSInvocations};
    std::map<uint32_t, WorkAction> work;
    collect_work(controller->GetRootActions(), work);
    if (work.empty())
    {
        std::fprintf(stderr, "No draw or dispatch actions found\n");
        return false;
    }

    const auto available = controller->EnumerateCounters();
    rdcarray<GPUCounter> counters;
    for (auto counter : fields)
        if (std::find(available.begin(), available.end(), counter) != available.end())
            counters.push_back(counter);

    // RenderDoc's Vulkan backend needs the mesh statistics pool even for fragment
    // counts from a mesh draw. A missing pool can otherwise look like zero work.
    for (const auto &[id, action] : work)
    {
        if (!std::strcmp(action.kind, "mesh")
                && std::find(counters.begin(), counters.end(), GPUCounter::MSInvocations) == counters.end())
        {
            std::fprintf(stderr, "Mesh statistics unavailable for event %u\n", id);
            return false;
        }
    }
    if (counters.empty() || std::find(available.begin(), available.end(), GPUCounter::EventGPUDuration)
            == available.end())
    {
        std::fprintf(stderr, "Work counters or GPU timestamps unavailable\n");
        return false;
    }

    std::puts("pass\tevent\tkind\toffset\tvs\tms\tprimitives\tps\tsamples\tcs\tseparate_time_ns");
    for (uint32_t pass = 0; pass < passes; ++pass)
    {
        // Pipeline statistics and precise occlusion queries can dominate short draws.
        // Fetch timestamps in their own replay, never from the statistics pass.
        for (const auto &result : controller->FetchCounters(counters))
        {
            auto it = work.find(result.eventId);
            if (it == work.end())
                continue;
            if (std::find(counters.begin(), counters.end(), result.counter) == counters.end()
                    || !it->second.counts.emplace(result.counter, result.value.u64).second)
            {
                std::fprintf(stderr, "Unexpected or duplicate counter at event %u\n", result.eventId);
                return false;
            }
        }
        if (auto status = controller->GetFatalErrorStatus(); !status.OK())
        {
            report("FetchCounters", status);
            return false;
        }
        for (const auto &result : controller->FetchCounters({GPUCounter::EventGPUDuration}))
        {
            auto it = work.find(result.eventId);
            if (it == work.end())
                continue;
            if (it->second.seconds >= 0 || result.counter != GPUCounter::EventGPUDuration
                    || !std::isfinite(result.value.d) || result.value.d < 0)
            {
                std::fprintf(stderr, "Invalid or duplicate timestamp at event %u\n", result.eventId);
                return false;
            }
            it->second.seconds = result.value.d;
        }
        if (auto status = controller->GetFatalErrorStatus(); !status.OK())
        {
            report("FetchCounters", status);
            return false;
        }
        for (auto &[id, action] : work)
        {
            if (action.seconds < 0 || action.counts.size() != counters.size())
            {
                std::fprintf(stderr, "Incomplete counters at event %u in pass %u\n", id, pass);
                return false;
            }
            std::printf("%u\t%u\t%s\t%llu", pass, id, action.kind, static_cast<unsigned long long>(action.offset));
            for (auto counter : fields)
            {
                const auto it = action.counts.find(counter);
                if (it == action.counts.end())
                    std::printf("\t-");
                else
                    std::printf("\t%llu", static_cast<unsigned long long>(it->second));
            }
            std::printf("\t%.0f\n", action.seconds * 1e9);
            action.seconds = -1;
            action.counts.clear();
        }
        if (std::fflush(stdout) || std::ferror(stdout))
            return false;
    }
    return true;
}

static VulkanShaderStage parse_stage(std::string_view value)
{
    for (const auto &entry : {std::pair{"vertex", &VKPipe::State::vertexShader},
            std::pair{"fragment", &VKPipe::State::fragmentShader}, std::pair{"compute", &VKPipe::State::computeShader},
            std::pair{"mesh", &VKPipe::State::meshShader}, std::pair{"task", &VKPipe::State::taskShader},
            std::pair{"geometry", &VKPipe::State::geometryShader}, std::pair{"hull", &VKPipe::State::tessControlShader},
            std::pair{"domain", &VKPipe::State::tessEvalShader}})
        if (value == entry.first)
            return entry.second;
    return nullptr;
}

int main(int argc, char **argv)
{
    const std::string_view mode = argc > 2 ? argv[2] : "";
    const bool list = mode == "--inventory";
    const bool extract = mode == "--texture";
    const bool loaded_textures = mode == "--loaded-texture";
    const bool texture_mode = extract || loaded_textures;
    const bool replace_textures = texture_mode && argc > 3 && std::string_view(argv[3]) == "--replace";
    const int first_texture = replace_textures ? 6 : 3;
    const int texture_arg_count = extract ? 3 : 2;
    const bool shader = mode == "--shader";
    const bool compare = mode == "--compare";
    const bool compare_map = mode == "--compare-map";
    const bool events = mode == "--events";
    const bool profile = mode == "--work-profile";
    const bool inspect = list || texture_mode || shader || events || profile;
    uint32_t passes = 0;
    uint32_t event = 0;
    const auto stage = shader && argc == 6 ? parse_stage(argv[4]) : nullptr;
    std::vector<TextureRequest> textures;
    std::map<uint64_t, bool> offsets;
    if (events)
    {
        for (int i = 3; i < argc; ++i)
        {
            uint64_t offset;
            if (!parse_number(argv[i], offset))
            {
                std::fprintf(stderr, "Invalid capture offset %s\n", argv[i]);
                return 2;
            }
            offsets.emplace(offset, false);
        }
    }
    if (texture_mode && argc >= first_texture && (argc - first_texture) % texture_arg_count == 0)
    {
        for (int i = first_texture; i < argc; i += texture_arg_count)
        {
            TextureRequest request = {0, 0, argv[i + texture_arg_count - 1]};
            if (extract && (!parse_number(argv[i], request.event) || !request.event))
                break;
            if (!parse_number(argv[i + texture_arg_count - 2], request.index))
                break;
            textures.push_back(request);
        }
    }
    if ((!inspect && !compare && !compare_map && argc != 3 && argc != 5)
            || (list && argc != 3)
            || (profile && (argc != 4 || !parse_number(argv[3], passes) || !passes))
            || (events && offsets.empty())
            || (texture_mode && (textures.empty()
                    || textures.size() != static_cast<size_t>((argc - first_texture) / texture_arg_count)))
            || (shader && (!stage || !parse_number(argv[3], event)))
            || (compare && (argc != 7 || !std::strcmp(argv[3], argv[6])))
            || (compare_map && (argc != 6 || !std::strcmp(argv[3], argv[5]))))
    {
        std::fprintf(stderr, "usage: replay-headless capture.rdc output.png [original.spv replacement.spv]\n"
                "       replay-headless capture.rdc --inventory\n"
                "       replay-headless capture.rdc --work-profile passes\n"
                "       replay-headless capture.rdc --events offset [...]\n"
                "       replay-headless capture.rdc --texture [--replace original.spv replacement.spv]"
                " event index output.{raw,png,exr} [...]\n"
                "       replay-headless capture.rdc --loaded-texture [--replace original.spv replacement.spv]"
                " index output.{raw,png,exr} [...]\n"
                "       replay-headless capture.rdc --shader event stage output.spv\n"
                "       replay-headless capture.rdc --compare baseline.png original.spv replacement.spv edited.png\n"
                "       replay-headless capture.rdc --compare-map baseline.png shader-map.tsv edited.png\n");
        return 2;
    }
    RENDERDOC_InitialiseReplay(GlobalEnvironment(), {});
    if (const char *serial = std::getenv("RDOC_XS_REPLAY_SERIAL_PIPELINES");
            serial && !std::strcmp(serial, "1"))
    {
        auto *setting = RENDERDOC_SetConfigSetting("Replay.Debug.SingleThreadedCompilation");
        if (!setting || setting->type.basetype != SDBasic::Boolean)
        {
            std::fprintf(stderr, "RenderDoc does not expose single-threaded pipeline compilation\n");
            RENDERDOC_ShutdownReplay();
            return 1;
        }
        setting->data.basic.b = true;
    }
    bool ok = false;
    const bool replace = replace_textures || compare || (!inspect && argc == 5);
    const auto set = replace ? reinterpret_cast<SetVulkanReplayShaderSubstitution>(
            dlsym(RTLD_DEFAULT, "RENDERDOC_SetVulkanReplayShaderSubstitution")) : nullptr;
    if (compare_map)
        ok = compare_shader_map(argv[1], argv[3], argv[4], argv[5]);
    else if (set)
    {
        const int before = replace_textures || compare ? 4 : 3;
        bytebuf original, candidate;
        if (!read_module(argv[before], original) || !read_module(argv[before + 1], candidate))
            std::fprintf(stderr, "Could not read the shader modules\n");
        else if (!replace_textures)
            ok = compare_loaded_presentations(argv[1], compare ? argv[3] : nullptr,
                    argv[compare ? 6 : 2], original, candidate, set);
        else if (auto *controller = open_replaced_capture(argv[1], original, candidate, set))
        {
            ok = extract_textures(controller, textures);
            controller->Shutdown();
        }
    }
    else if (replace_textures)
        std::fprintf(stderr, "Texture substitution requires the RenderDoc load-time shader patch\n");
    else if (auto *controller = open_capture(argv[1]))
    {
        if (list)
        {
            inventory(controller);
            ok = !std::ferror(stdout);
        }
        else if (profile)
            ok = profile_work(controller, passes);
        else if (texture_mode)
            ok = extract_textures(controller, textures);
        else if (events)
            ok = print_events(controller, offsets);
        else if (shader)
            ok = extract_shader(controller, event, stage, argv[5]);
        else if (compare)
            ok = save_present(controller, argv[3], nullptr, nullptr)
                    && save_present(controller, argv[6], argv[4], argv[5]);
        else
            ok = save_present(controller, argv[2], argc == 5 ? argv[3] : nullptr, argc == 5 ? argv[4] : nullptr);
        controller->Shutdown();
    }
    RENDERDOC_ShutdownReplay();
    return ok ? 0 : 1;
}
