#pragma once
#include <string>
namespace lhdc {
// The media session that was playing when the request was made. The session
// broker reports the state of the session, so the outcome can say whether
// there was anything to pause.
struct MediaPauseOutcome {
    bool session_found=false;
    bool was_playing=false;
    bool paused=false;
    unsigned playback_status=0;
    std::string application;
    std::string error;
};
// Reads the current media session without changing anything.
MediaPauseOutcome inspect_media_session();
// Pauses the media session that is playing. Nothing is paused when no session
// is active or when the session is not playing.
MediaPauseOutcome pause_current_media();
}
