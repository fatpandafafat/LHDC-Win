#pragma once
#include <string>
namespace lhdc {
// Windows keeps the spatial audio renderer that an endpoint uses in the
// endpoint property store. The record names the renderer, the package that
// provides it and the endpoint it was registered for. An endpoint without
// that record has no renderer, which is the "off" state the sound settings
// show for a device.
struct SpatialAudioState {
    bool endpoint_present=false;
    bool renderer_registered=false;
    std::string renderer;
    bool system_effects_disabled=false;
};
// Reads the state without changing anything.
SpatialAudioState spatial_audio_state();
// Reports the state as a JSON line.
void inspect_spatial_audio();
// Enforces the policy on the headphone endpoint. With force_off the renderer
// record is removed and the system effect chain is disabled, so no spatial
// renderer can process the audio. Without it the system effect chain is
// restored and the renderer record is left to Windows.
// Returns true when the endpoint was changed.
bool apply_spatial_audio_policy(bool force_off);
}
