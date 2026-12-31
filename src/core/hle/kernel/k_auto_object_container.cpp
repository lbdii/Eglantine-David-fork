// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/hle/kernel/k_auto_object_container.h"

namespace Kernel {

// Nothing ever reads the list of the kernel's objects. Kept as a tree through the objects
// themselves, it broke when one was freed while still in it, and the emulator crashed at some later
// object (the settings applied again as Mario Party's controller window closed).
void KAutoObjectWithListContainer::Register(KAutoObjectWithList*) {}
void KAutoObjectWithListContainer::Unregister(KAutoObjectWithList*) {}

} // namespace Kernel
