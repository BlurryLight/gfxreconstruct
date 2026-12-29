// UE Runtime Trigger Bridge for LunarG GFXReconstruct (libVkLayer_gfxreconstruct.so)
//
// Drop this file into LunarG/gfxreconstruct (e.g. framework/encode/ue_capture_bridge.cpp),
// add it to framework/encode/CMakeLists.txt, and wire the 3 small hooks in
// CommonCaptureManager::CheckStartCaptureForTrackMode() / CheckContinueCaptureForWriteMode()
// as described in Tools/README_BuildLayer.md.

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#if defined(_WIN32)
#define GFXRECON_UE_EXPORT extern "C" __declspec(dllexport)
#else
#define GFXRECON_UE_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace gfxrecon
{
namespace ue_bridge
{

// Matches EGfxReconstructCaptureState in IGfxReconstructPlugin.h
enum class CaptureState : int32_t
{
    Disabled       = 0,
    Idle           = 1,
    TriggerPending = 2,
    Capturing      = 3,
    Completed      = 4,
    Error          = 5,
};

struct BridgeControl
{
    std::mutex              mutex;
    std::atomic<int32_t>    state{ static_cast<int32_t>(CaptureState::Idle) };
    std::atomic<bool>       start_requested{ false };
    std::atomic<bool>       stop_requested{ false };
    std::atomic<uint32_t>   requested_frames{ 2 };
    std::atomic<uint32_t>   captured_frames{ 0 };
    std::string             requested_output_path;
    std::string             last_completed_path;
};

static BridgeControl& GetBridge()
{
    static BridgeControl instance;
    return instance;
}

// -----------------------------------------------------------------------------
// Hooks to call from CommonCaptureManager (framework/encode/capture_manager.cpp)
// -----------------------------------------------------------------------------

// Hook 1: Call inside CommonCaptureManager::CheckStartCaptureForTrackMode()
// (where GFXReconstruct checks the hotkey trigger).
// If this returns true, set capture_file_name = out_path, start State Snapshot + Write mode.
bool ConsumeStartTrigger(std::string& out_path, uint32_t& out_num_frames)
{
    BridgeControl& b = GetBridge();
    if (!b.start_requested.exchange(false))
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(b.mutex);
    out_path       = b.requested_output_path;
    out_num_frames = b.requested_frames.load();
    b.captured_frames.store(0);
    b.stop_requested.store(false);
    b.state.store(static_cast<int32_t>(CaptureState::Capturing));
    return true;
}

// Hook 2: Call at frame boundary inside CommonCaptureManager::CheckContinueCaptureForWriteMode()
// (after incrementing the frame counter in write mode).
// If this returns true, finish the current capture file and switch back to kCaptureModeTrack.
bool ShouldStopCaptureAfterFrame()
{
    BridgeControl& b = GetBridge();
    if (b.stop_requested.exchange(false))
    {
        return true;
    }

    const uint32_t done   = b.captured_frames.fetch_add(1) + 1;
    const uint32_t target = b.requested_frames.load();
    return (target > 0) && (done >= target);
}

// Hook 3: Call immediately after CommonCaptureManager closes the capture file and
// returns to kCaptureModeTrack.
void NotifyCaptureCompleted(const std::string& final_file_path, bool success)
{
    BridgeControl& b = GetBridge();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (success)
    {
        b.last_completed_path = final_file_path;
        b.state.store(static_cast<int32_t>(CaptureState::Completed));
    }
    else
    {
        b.state.store(static_cast<int32_t>(CaptureState::Error));
    }
}

} // namespace ue_bridge
} // namespace gfxrecon

// -----------------------------------------------------------------------------
// Exported C ABI resolved by UE via FPlatformProcess::GetDllExport()
// -----------------------------------------------------------------------------

GFXRECON_UE_EXPORT bool GfxRecon_UE_TriggerCapture(const char* output_file_path, uint32_t num_frames)
{
    using namespace gfxrecon::ue_bridge;
    BridgeControl& b = GetBridge();

    const int32_t cur = b.state.load();
    if (cur == static_cast<int32_t>(CaptureState::TriggerPending) ||
        cur == static_cast<int32_t>(CaptureState::Capturing))
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(b.mutex);
        b.requested_output_path = (output_file_path != nullptr) ? output_file_path : "";
    }

    b.requested_frames.store((num_frames > 0) ? num_frames : 2);
    b.stop_requested.store(false);
    b.state.store(static_cast<int32_t>(CaptureState::TriggerPending));
    b.start_requested.store(true);
    return true;
}

GFXRECON_UE_EXPORT bool GfxRecon_UE_StopCapture()
{
    using namespace gfxrecon::ue_bridge;
    BridgeControl& b = GetBridge();

    const int32_t cur = b.state.load();
    if (cur != static_cast<int32_t>(CaptureState::TriggerPending) &&
        cur != static_cast<int32_t>(CaptureState::Capturing))
    {
        return false;
    }

    b.stop_requested.store(true);
    return true;
}

GFXRECON_UE_EXPORT int32_t GfxRecon_UE_GetCaptureState()
{
    return gfxrecon::ue_bridge::GetBridge().state.load();
}

GFXRECON_UE_EXPORT uint32_t GfxRecon_UE_GetLastCaptureFile(char* out_buffer, uint32_t buffer_size)
{
    using namespace gfxrecon::ue_bridge;
    if (out_buffer == nullptr || buffer_size == 0)
    {
        return 0;
    }

    BridgeControl& b = GetBridge();
    std::lock_guard<std::mutex> lock(b.mutex);
    const std::string& path = b.last_completed_path.empty() ? b.requested_output_path : b.last_completed_path;
    if (path.empty())
    {
        out_buffer[0] = '\0';
        return 0;
    }

    const size_t copy_len = (path.size() < static_cast<size_t>(buffer_size - 1))
                                ? path.size()
                                : static_cast<size_t>(buffer_size - 1);
    std::memcpy(out_buffer, path.data(), copy_len);
    out_buffer[copy_len] = '\0';
    return static_cast<uint32_t>(copy_len);
}
