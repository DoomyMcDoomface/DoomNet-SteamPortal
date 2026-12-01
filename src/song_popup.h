#pragma once

#include <cstdint>
#include <string>

namespace doomnet {

enum class SongPopupPlace {
    Off,
    TopMiddle,
    BottomMiddle,
    BottomRight,
    BottomLeft,
    TopRight,
    TopLeft,
};

struct SongPopupShow {
    std::string title;
    std::string artist;
    std::string art_path;
    SongPopupPlace place = SongPopupPlace::TopMiddle;
    uint64_t seq = 0;
};

enum class SongPopupPhase { Idle, Enter, Hold, Exit };

struct SongPopupModel {
    SongPopupPhase phase = SongPopupPhase::Idle;
    double phase_time = 0;
    double shown = 0;
    double exit_from = 1;
    SongPopupPlace place = SongPopupPlace::TopMiddle;
    std::string title;
    std::string artist;
    std::string art_path;
    bool has_pending = false;
    SongPopupShow pending;
};

SongPopupPlace song_popup_place_from(const std::string& value);
bool song_popup_from_bottom(SongPopupPlace place);
double song_popup_ease(double shown);
double song_popup_scroll(double text_width, double view_width, double hold_elapsed);

void song_popup_request(SongPopupModel& model, const SongPopupShow& show);
void song_popup_advance(SongPopupModel& model, double dt);

void song_popup_poll(const std::wstring& root);
void song_popup_stop();

}  // namespace doomnet
