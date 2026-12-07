#pragma once
#include "../core/types.hpp"

namespace mg {
inline constexpr Ms buttonDebounce = 35;
enum class ButtonLevel : uint8_t { unknown, released, pressed };

class StartButton {
public:
    void sample(bool low,Ms now,bool blocked,uint32_t stops) {
        if (low) {
            releasedSince_=none;
            // A press that begins while busy stays blocked through debounce.
            if (pressedSince_==none) {
                pressedSince_=now; sent_=false; pressBlocked_=blocked; pressStop_=stops;
            }
            if (now-pressedSince_>=buttonDebounce) {
                level_=ButtonLevel::pressed;
                if (armed_ && !sent_ && !edge_) {
                    sent_=true; armed_=false; edge_=true;
                    busyEdge_=pressBlocked_; edgeStop_=pressStop_;
                }
            }
        } else {
            pressedSince_=none; sent_=false;
            if (releasedSince_==none) releasedSince_=now;
            if (now-releasedSince_>=buttonDebounce) {
                level_=ButtonLevel::released;
                armed_=true;
            }
        }
    }
    bool takeEdge(uint32_t stops,bool& busy) {
        const bool edge=edge_;
        busy=edge && (busyEdge_ || edgeStop_!=stops);
        edge_=false;
        return edge;
    }
    ButtonLevel level() const { return level_; }
private:
    Ms pressedSince_=none, releasedSince_=none;
    uint32_t pressStop_=0, edgeStop_=0;
    bool armed_=false, sent_=false, edge_=false, busyEdge_=false, pressBlocked_=false;
    ButtonLevel level_=ButtonLevel::unknown;
};

class StopButton {
public:
    void sample(bool low,Ms now,bool& held,uint32_t& stops) {
        if (low) {
            releasedSince_=none;
            if (!held) { ++stops; held=true; }
            known_=true;
        } else if (held || !known_) {
            if (releasedSince_==none) releasedSince_=now;
            if (now-releasedSince_>=buttonDebounce) {
                held=false;
                known_=true;
            }
        }
    }
    ButtonLevel level(bool held) const {
        if (!known_) return ButtonLevel::unknown;
        return held ? ButtonLevel::pressed : ButtonLevel::released;
    }
private:
    Ms releasedSince_=none;
    bool known_=false;
};

inline ButtonState observedButtons(ButtonLevel green,ButtonLevel red) {
    if (green==ButtonLevel::unknown || red==ButtonLevel::unknown) return ButtonState::unknown;
    return ButtonState((green==ButtonLevel::pressed ? 1U : 0U) | (red==ButtonLevel::pressed ? 2U : 0U));
}
}
