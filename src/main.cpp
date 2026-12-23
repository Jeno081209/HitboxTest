// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// 碰撞箱测试模组 —— preloader 生命周期入口（唯一导出符号 PLGetModRegistration）。
#include <pl/Mod.hpp>

#include "HitboxTest.hpp"

namespace {

class HitboxTestMod {
public:
    static HitboxTestMod &instance() {
        static HitboxTestMod mod;
        return mod;
    }
    bool load(pl::mod::ModContext &c) { return hitboxtest::TestMod::instance().load(c); }
    bool enable(pl::mod::ModContext &c) { return hitboxtest::TestMod::instance().enable(c); }
    bool disable(pl::mod::ModContext &c) { return hitboxtest::TestMod::instance().disable(c); }
    bool unload(pl::mod::ModContext &c) { return hitboxtest::TestMod::instance().unload(c); }
};

} // namespace

PL_REGISTER_MOD(HitboxTestMod, HitboxTestMod::instance())
