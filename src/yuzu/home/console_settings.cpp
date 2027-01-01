// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <string_view>
#include <vector>
#include <QSettings>
#include <QString>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "yuzu/home/console_settings.h"

namespace ConsoleSettings {
namespace {
int current = 2;

QSettings File() {
    return QSettings{QString::fromStdString(Common::FS::PathToUTF8String(
                         Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) /
                         "consoles.ini")),
                     QSettings::IniFormat};
}

std::vector<Settings::BasicSetting*> Owned() {
    using Settings::Category;
    // The computer's, whatever the console.
    constexpr std::array<std::string_view, 3> shared{"vulkan_device", "backend", "gpu_driver"};
    std::vector<Settings::BasicSetting*> owned;
    for (const Category category :
         {Category::Core, Category::Cpu, Category::CpuUnsafe, Category::Renderer,
          Category::RendererAdvanced, Category::RendererHacks, Category::RendererExtensions,
          Category::RendererMemory}) {
        const auto it = Settings::values.linkage.by_category.find(category);
        if (it == Settings::values.linkage.by_category.end()) {
            continue;
        }
        for (Settings::BasicSetting* const setting : it->second) {
            if (setting->Save() && setting->GetCategory() == category && std::ranges::find(shared, setting->GetLabel()) == shared.end()) {
                owned.push_back(setting);
            }
        }
    }
    // Kept among the others, but about speed.
    constexpr std::array<std::string_view, 3> apart{"fast_cpu_time", "fast_gpu_time", "debug_knobs"};
    for (const Category category : {Category::System, Category::Debugging}) {
        for (Settings::BasicSetting* const setting :
             Settings::values.linkage.by_category[category]) {
            if (std::ranges::find(apart, setting->GetLabel()) != apart.end()) {
                owned.push_back(setting);
            }
        }
    }
    return owned;
}

QString Name(int console, const Settings::BasicSetting& setting) {
    return QStringLiteral("switch%1/%2").arg(console).arg(QString::fromStdString(setting.GetLabel()));
}
} // namespace

int Current() {
    return current;
}

void Keep() {
    QSettings file = File();
    for (const Settings::BasicSetting* const setting : Owned()) {
        file.setValue(Name(current, *setting), QString::fromStdString(setting->ToStringGlobal()));
    }
    file.setValue(QStringLiteral("current"), current);
}

void Use(int console) {
    static bool first = true;
    if (first) { // Which one the settings file holds
        first = false;
        current = File().value(QStringLiteral("current"), 2).toInt() == 1 ? 1 : 2;
    }
    if (console != 1 && console != 2) {
        return;
    }
    if (console == current) {
        return;
    }
    Keep();
    current = console;
    QSettings file = File();
    for (Settings::BasicSetting* const setting : Owned()) {
        // Never set for that console: the emulator's own values, not the other's (the settings
        // made for the Switch 2 crashed and sped up games of the first one).
        const QVariant value = file.value(Name(console, *setting));
        setting->LoadString(value.isValid() ? value.toString().toStdString()
                                            : setting->DefaultToString());
    }
    file.setValue(QStringLiteral("current"), current);
    LOG_INFO(Frontend, "Settings of the Switch {}", console);
}

void PutInOther(const Settings::BasicSetting& setting, unsigned value) {
    QSettings file = File();
    const int other = current == 1 ? 2 : 1;
    if (file.contains(Name(other, setting))) {
        file.setValue(Name(other, setting), value);
    }
}
} // namespace ConsoleSettings
