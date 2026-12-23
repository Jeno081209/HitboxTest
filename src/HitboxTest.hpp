// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#pragma once
#include <pl/Mod.hpp>

namespace hitboxtest {
struct TestMod {
    static TestMod &instance();
    bool load(pl::mod::ModContext &);
    bool enable(pl::mod::ModContext &);
    bool disable(pl::mod::ModContext &);
    bool unload(pl::mod::ModContext &);
    void registerMenu(const std::string &modId);
};
} // namespace hitboxtest
