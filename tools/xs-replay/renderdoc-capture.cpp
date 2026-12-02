#include "renderdoc_replay.h"

#include <charconv>
#include <chrono>
#include <cstdio>
#include <string_view>

extern "C" void renderdoc__replay__marker() {}

static void list_targets()
{
    uint32_t identity = 0;
    while ((identity = RENDERDOC_EnumerateRemoteTargets("", identity)))
    {
        auto *target = RENDERDOC_CreateTargetControl("", identity, "xs-replay", false);
        if (!target)
            continue;
        if (target->Connected())
            std::printf("%u %u %s %s\n", identity, target->GetPID(),
                    target->GetTarget().c_str(), target->GetAPI().c_str());
        target->Shutdown();
    }
}

static bool capture_pair(uint32_t identity)
{
    auto *target = RENDERDOC_CreateTargetControl("", identity, "xs-replay", false);
    if (!target)
    {
        std::fprintf(stderr, "Could not connect to RenderDoc target %u\n", identity);
        return false;
    }
    if (!target->Connected())
    {
        std::fprintf(stderr, "RenderDoc target %u is busy or disconnected\n", identity);
        target->Shutdown();
        return false;
    }
    target->TriggerCapture(2);
    std::printf("Capture requested from %s (PID %u)\n", target->GetTarget().c_str(), target->GetPID());
    std::fflush(stdout);

    uint32_t first = 0;
    bool complete = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    while (target->Connected() && std::chrono::steady_clock::now() < deadline)
    {
        const auto message = target->ReceiveMessage();
        if (message.type == TargetControlMessageType::Disconnected)
            break;
        if (message.type != TargetControlMessageType::NewCapture)
            continue;
        const auto &capture = message.newCapture;
        std::printf("Frame %u (%llu bytes) %s\n", capture.frameNumber,
                static_cast<unsigned long long>(capture.byteSize), capture.path.c_str());
        std::fflush(stdout);
        if (first)
        {
            complete = capture.frameNumber == first + 1;
            break;
        }
        first = capture.frameNumber;
    }
    target->Shutdown();
    if (!complete)
        std::fprintf(stderr, "Did not receive two consecutive frames from target %u\n", identity);
    return complete;
}

int main(int argc, char **argv)
{
    if (argc == 1)
    {
        list_targets();
        return 0;
    }
    const std::string_view value = argv[1];
    const auto end = value.data() + value.size();
    uint32_t identity = 0;
    const auto parsed = std::from_chars(value.data(), end, identity);
    if (argc != 2 || !identity || parsed.ec != std::errc() || parsed.ptr != end)
    {
        std::fprintf(stderr, "usage: renderdoc-capture [target-id]\n");
        return 2;
    }
    return capture_pair(identity) ? 0 : 1;
}
