// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

#include "common/param_package.h"
#include "common/settings_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_types.h"

/// One button of a controller works one button of the console: what is given to a new one is taken
/// from the one that had it, where both used to be pressed together.
namespace InputConflict {

/// The same button, key, trigger or stick of the same device, whatever its options.
[[nodiscard]] inline bool Same(const Common::ParamPackage& a, const Common::ParamPackage& b) {
    const auto like = [&](const char* key, const char* missing) {
        return a.Get(key, std::string{missing}) == b.Get(key, std::string{missing});
    };
    if (a.Get("engine", "").empty() || !like("engine", "")) {
        return false;
    }
    if (a.Get("engine", "") == "keyboard") {
        return a.Has("code") && like("code", "");
    }
    if (!like("guid", "") || !like("port", "0") || !like("pad", "0")) {
        return false;
    }
    if (a.Has("axis_x") || b.Has("axis_x")) {
        const auto x = a.Get("axis_x", ""), y = a.Get("axis_y", "");
        const auto other_x = b.Get("axis_x", ""), other_y = b.Get("axis_y", "");
        return (x == other_x && y == other_y) || (x == other_y && y == other_x);
    }
    return (a.Has("button") || a.Has("hat") || a.Has("axis")) && like("button", "") &&
           like("hat", "") && like("direction", "") && like("axis", "") && like("invert", "+");
}

/// Takes `input` from whatever works with it on this controller. To be called before it is given to
/// its new button.
inline void Free(Core::HID::EmulatedController& controller, const Common::ParamPackage& input) {
    namespace Button = Settings::NativeButton;
    const auto type = controller.GetNpadStyleIndex(true);
    const bool single = type == Core::HID::NpadStyleIndex::JoyconLeft ||
                        type == Core::HID::NpadStyleIndex::JoyconRight;
    for (int i = 0; i < Button::NumButtons; ++i) {
        // SL and SR are only there on a Joy-Con held alone: elsewhere they may share another's.
        if (!single && (i == Button::SLLeft || i == Button::SRLeft || i == Button::SLRight ||
                        i == Button::SRRight)) {
            continue;
        }
        if (Same(controller.GetButtonParam(i), input)) {
            controller.SetButtonParam(i, {});
        }
    }
    for (int i = 0; i < Settings::NativeAnalog::NumAnalogs; ++i) {
        Common::ParamPackage stick = controller.GetStickParam(i);
        if (Same(stick, input)) {
            controller.SetStickParam(i, {});
            continue;
        }
        if (stick.Get("engine", "") != "analog_from_button") {
            continue;
        }
        bool changed = false;
        for (const char* const side : {"up", "down", "left", "right", "modifier"}) {
            if (stick.Has(side) && Same(Common::ParamPackage{stick.Get(side, "")}, input)) {
                stick.Erase(side);
                changed = true;
            }
        }
        if (changed) {
            controller.SetStickParam(i, stick);
        }
    }
}

} // namespace InputConflict
