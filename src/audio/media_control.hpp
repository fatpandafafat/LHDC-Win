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
    // Every session the broker knows, and the ones this request paused.
    unsigned sessions=0;
    unsigned paused_sessions=0;
    std::string paused_applications;
};
// Reads the current media session without changing anything.
MediaPauseOutcome inspect_media_session();
// Pauses every media session that is playing. The current session the
// broker names is only the one that last had focus; the stream that lost the
// headphones can come from any of them. Nothing is paused when no session
// plays.
MediaPauseOutcome pause_current_media();
}
