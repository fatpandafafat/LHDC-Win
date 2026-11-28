#include "media_control.hpp"
#include "host/json.hpp"
#include <windows.h>
#include <objbase.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#include <iostream>
#include <syncstream>
namespace lhdc {
namespace {
using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession;
using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager;
using winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionPlaybackStatus;
// The session broker lives in the user session, so the request needs an
// apartment of its own. The caller runs on a service thread that has none.
class Apartment {
public:
    Apartment() { initialized_=SUCCEEDED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)); }
    ~Apartment() { if(initialized_) CoUninitialize(); }
    bool initialized() const { return initialized_; }
private:
    bool initialized_=false;
};
struct SessionView {
    GlobalSystemMediaTransportControlsSession session{nullptr};
    std::string application;
    unsigned status=0;
    std::string error;
};
// Reads the session that the broker reports as current, together with its
// playback state.
SessionView read_session() {
    SessionView view;
    try {
        auto manager=GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        view.session=manager.GetCurrentSession();
        if(!view.session) { view.error="No media session is active"; return view; }
        view.application=winrt::to_string(view.session.SourceAppUserModelId());
        view.status=static_cast<unsigned>(view.session.GetPlaybackInfo().PlaybackStatus());
    } catch(const winrt::hresult_error& error) {
        view.error="WinRT error "+std::to_string(static_cast<unsigned long>(error.code()))+": "+winrt::to_string(error.message());
    } catch(const std::exception& error) {
        view.error=error.what();
    }
    return view;
}
}
MediaPauseOutcome inspect_media_session() {
    MediaPauseOutcome outcome;
    Apartment apartment;
    if(!apartment.initialized()) { outcome.error="COM initialization failed"; return outcome; }
    const auto view=read_session();
    outcome.session_found=static_cast<bool>(view.session);
    outcome.application=view.application;
    outcome.playback_status=view.status;
    outcome.error=view.error;
    outcome.was_playing=view.status==static_cast<unsigned>(GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
    return outcome;
}
MediaPauseOutcome pause_current_media() {
    MediaPauseOutcome outcome;
    Apartment apartment;
    if(!apartment.initialized()) { outcome.error="COM initialization failed"; return outcome; }
    const auto view=read_session();
    outcome.session_found=static_cast<bool>(view.session);
    outcome.application=view.application;
    outcome.playback_status=view.status;
    if(!view.session) {
        outcome.error=view.error.empty()?"No media session is active":view.error;
    } else if(view.status!=static_cast<unsigned>(GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing)) {
        outcome.error="The media session is not playing";
    } else {
        outcome.was_playing=true;
        try {
            outcome.paused=view.session.TryPauseAsync().get();
            if(!outcome.paused) outcome.error="The media session refused the pause";
        } catch(const winrt::hresult_error& error) {
            outcome.error="WinRT error "+std::to_string(static_cast<unsigned long>(error.code()))+": "+winrt::to_string(error.message());
        } catch(const std::exception& error) {
            outcome.error=error.what();
        }
    }
    // The caller reports the outcome, so the result can also be written to a
    // file for a request that runs in another process.
    return outcome;
}
}