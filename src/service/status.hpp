#pragma once
namespace lhdc {
bool adaptive_bitrate_enabled();
// The headphone endpoint keeps no spatial audio renderer, so Dolby Atmos and
// the other renderers do not process the stream. Enabled unless the setting
// says otherwise.
bool spatial_audio_enabled();
// The media that played to the headphones is paused when the link drops.
bool pause_on_disconnect_enabled();
// A stream that carries only digital silence is suspended, so a headphone
// connected to several devices is free to play from another one.
bool suspend_on_silence_enabled();
void publish_active_bitrate(unsigned kbps);
void publish_active_format(unsigned sample_rate, unsigned bits);
// The rate the profile asks for. The adaptive control may be playing a lower
// one, so the ceiling and the live rate are published separately.
void publish_active_ceiling(unsigned kbps);
unsigned read_active_ceiling();
void inspect_audio_service();
// The live bitrate the service publishes, read from the registry alone. It
// touches neither the Bluetooth stack nor the device tree, so a panel that
// polls it does not query the radio while the earbuds are playing.
void inspect_active_bitrate();
}
