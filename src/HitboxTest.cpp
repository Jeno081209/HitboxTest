// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// 碰撞箱测试模组 v0.2
//
// ① 把附近**生物**的 AABB 换成"影子箱"（扩好的副本），Actor+0x230 指向它，
//    绕开引擎每 tick 重算内容的问题；玩家的箱子一律不碰（v0.1 卡脚的教训）。
// ② 把影子箱用 2D 线段投影画出来：眼位+朝向自算视图/投影，FOV 可校准。
//    用启动器的 Line 绘制原语，不碰 GL。
//
// 依据（均来自「战斗辅助」实测过的 26.62 证据）：
//   Actor+0x230 = AABBShapeComponent（6 float），Actor+0x238 = 旋转组件(pitch,yaw)，
//   NormalTick / ActorFetchNearbyActorsSorted / ActorIsPlayer 三条签名唯一命中。

#include "HitboxTest.hpp"

#include "plui/Motion.hpp"
#include "Language.hpp"
#include <pladdr.hpp>
#include <plcfg.hpp>
#include "Render3D.hpp"
#include "icon_data.h"

#include <pl/Mod.hpp>
#include <pl/Logger.hpp>
#include <pl/Input.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace hitboxtest {
namespace {

constexpr const char *kGameLib = "libminecraftpe.so";
constexpr const char *kModuleId = "HitboxTest";
using DisplayNameFn = std::string (*)(void *);
DisplayNameFn g_displayName = nullptr;

constexpr std::size_t kActorAabb = 0x230;

constexpr const char *kNormalTickPattern =
    "E8 0F 19 FC FD 7B 01 A9 FC 6F 02 A9 FA 67 03 A9 F8 5F 04 A9 F6 57 05 A9 "
    "F4 4F 06 A9 FD 43 00 91 FF C3 09 D1 54 D0 3B D5 F3 03 00 AA 88 16 40 F9";

// 深锚点：与函数头无关。别的 mod（如 AutoTotem）先钩同一个 LocalPlayer::normalTick
// 会改写函数头，上面那条头部锚定的模式随即失配 —— 那时用这条。
constexpr const char *kNormalTickDeepPattern =
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 "
    "54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39";

constexpr const char *kFetchNearbyPattern =
    "FF 83 03 D1 FD 7B 08 A9 FC 6F 09 A9 FA 67 0A A9 F8 5F 0B A9 F6 57 0C A9 "
    "F4 4F 0D A9 FD 03 02 91 5B D0 3B D5 F3 03 08 AA F5 03 02 2A 68 17 40 F9";

// 引擎的"实体显示名"函数（std::string getDisplayName()，this=x0，sret=x8）。
// 模式取自 EntityTag 内嵌的 kDisplaySignature（26.62/26.66 两边都唯一命中）：
//   26.62 @0xF3FE350 / 26.66 @0xF3FE898
constexpr const char *kDisplayNamePattern =
    "FF 83 02 D1 FD 7B 07 A9 F6 57 08 A9 F4 4F 09 A9 FD C3 01 91 56 D0 3B D5 "
    "F3 03 08 AA 01 08 80 52 C8 16 40 F9 F4 03 00 AA A8 83 1F F8";

constexpr const char *kIsPlayerPattern =
    "09 08 40 F9 EA B1 84 52 AA 2B BF 72 2B A1 43 A9 08 01 0B CB 08 FD 43 D3 "
    "08 05 00 51 0C 01 0A 8A 08 18 40 B9 6B 0D 0C 8B 2C 29 40 F9 6B 01 40 F9 "
    "7F 05 00 B1 40 03 00 54 8B 15 0B 8B 6D 09 40 B9";

struct Vec3 { float x, y, z; };
struct DistanceSortedActor { void *actor; float distance; float pad; };
struct ActorVec { DistanceSortedActor *begin, *end, *cap; };

using TickFn = void (*)(void *actor);
using IsPlayerFn = bool (*)(void *actor);
using FetchFn = ActorVec (*)(void *self, Vec3 *extent, int filter);

TickFn g_tickOriginal = nullptr;
IsPlayerFn g_isPlayer = nullptr;
FetchFn g_fetch = nullptr;

std::string g_logPath;
// ---------------------------------------------------------------------------
// 诊断日志：写到公共目录（mod 实际在启动器私有 cache 里，读写都拿不到）
// ---------------------------------------------------------------------------
const std::string &diagPath() {
    static const std::string path = []() -> std::string {
        const char *candidates[] = {
            "/storage/emulated/0/Android/media/com.wisebreeze.launcher/hitbox_diag.log",
            "/storage/emulated/0/Android/media/org.levimc.launcher/hitbox_diag.log",
            nullptr,
        };
        for (int i = 0; candidates[i]; ++i) {
            if (FILE *f = fopen(candidates[i], "a")) {
                fclose(f);
                return std::string(candidates[i]);
            }
        }
        return std::string();
    }();
    return path;
}

void diagLine(const char *fmt, ...) {
    const std::string &path = diagPath();
    if (path.empty()) return;
    FILE *f = fopen(path.c_str(), "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, f);
    fputc('\n', f);
    fclose(f);
}

JavaVM *g_vm = nullptr;
int g_scrW = 0, g_scrH = 0;

std::atomic<bool> g_enabled{true};
std::atomic<bool> g_render{true};
std::atomic<float> g_expand{1.0f};
std::atomic<float> g_expandY{0.0f};
std::atomic<bool> g_expandPlayers{false};   // 是否也放大其他玩家（本地玩家永远不碰）      // 竖直外扩（格）
std::atomic<float> g_btnX{0.86f}, g_btnY{0.62f};   // 归一化位置（0~1）
std::atomic<float> g_btnSize{110.0f};              // 像素
std::atomic<float> g_btnOpacity{0.85f};
std::atomic<bool> g_btnHidden{false};
// 按钮模块（HitboxBtn）的总开关。关掉时启动器不再画我们提交的叠加层，但触摸回调仍然活着，
// 会出现"按钮看不见却还能点"（2026-11-21 使用者反馈）；所以绘制与触摸都要看这一位。
std::atomic<bool> g_btnModuleEnabled{true};
std::atomic<bool> g_customLabels{true};   // 我们自己的实体名（与 EntityTag 互不影响）
std::atomic<float> g_range{20.0f};          // 0 = 不限（内部用 512 格）
std::atomic<int> g_maxBoxes{64};          // 0 = 不限（内部上限 256）
std::atomic<float> g_width{2.0f};
std::atomic<bool> g_occlude{false};
std::atomic<int> g_logged{0};

// 影子箱池。
// 2026-11-16 加固：原来槽位里缓存一次"引擎 AABB 组件指针"就不再更新。
// 但实体的组件在死亡/重生/切维度/状态刷新时会被引擎替换，缓存随即失效 ——
// 典型症状就是"人死了箱子还留在原地""有的人不放大"。
// 现在每帧都做：还原字段 → 重读引擎当前组件（顺带拿到最新坐标）→ 外扩 → 重新指向；
// 并且按"多少帧没再出现"回收槽位（池子只有 128 个，不回收迟早会满）。
struct ShadowBox {
    void *actor;
    float *real;             // 引擎当前的 AABB 组件（每帧刷新）
    float box[6];
    std::uint32_t lastSeen;  // 帧号
};
constexpr int kMaxShadow = 256;
constexpr int kMaxBoxCap = 256;   // 渲染盒子上限（0=不限时用这个兜底）
constexpr std::uint32_t kStaleFrames = 10;   // ~0.5 秒没再出现就回收（越短，冻结窗口越小）
ShadowBox g_shadow[kMaxShadow];
bool sanePointer(const void *p);   // 定义在后，这里先声明
std::uint32_t g_frame = 0;

ShadowBox *findShadow(void *actor) {
    if (!actor) return nullptr;
    for (auto &s : g_shadow) {
        if (s.actor == actor) return &s;
    }
    return nullptr;
}

void dropShadow(ShadowBox &s) { s = ShadowBox{}; }

// 把 Actor+0x230 指回引擎那份。只在"字段确实还指着我们的影子箱"时才写，
// 引擎已经换过组件时就不动它（否则会把引擎的新组件写没）。
void restoreField(void *actor, ShadowBox &s) {
    if (!actor || !s.real || !sanePointer(actor)) return;
    auto *field = reinterpret_cast<void **>(static_cast<unsigned char *>(actor) + kActorAabb);
    if (*field == static_cast<void *>(s.box)) *field = s.real;
}

void restoreAllShadows() {
    for (auto &s : g_shadow) {
        if (s.actor && s.real) restoreField(s.actor, s);
        dropShadow(s);
    }
}

ShadowBox *claimShadow(void *actor, float *real) {
    for (auto &s : g_shadow) {
        if (!s.actor) {
            s = ShadowBox{};
            s.actor = actor;
            s.real = real;
            return &s;
        }
    }
    return nullptr;
}

// 从引擎组件取坐标并写入影子箱（不做指针替换）
void expandInto(ShadowBox &s, float expand, float expandY) {
    const float *src = s.real;
    if (!src) return;
    for (int i = 0; i < 6; ++i) {
        if (!std::isfinite(src[i])) return;
    }
    s.box[0] = src[0] - expand;
    s.box[1] = src[1] - expandY;
    s.box[2] = src[2] - expand;
    s.box[3] = src[3] + expand;
    s.box[4] = src[4] + expandY;
    s.box[5] = src[5] + expand;
}

void logLine(char level, const char *fmt, ...) {
    if (g_logPath.empty()) return;
    FILE *f = fopen(g_logPath.c_str(), "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(f, "[%c] %s\n", level, buf);
    fclose(f);
    __android_log_print(ANDROID_LOG_INFO, "HitboxTest", "%s", buf);
}

bool sanePointer(const void *p) {
    if (!p) return false;
    const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(p) & 0x00FFFFFFFFFFFFFFULL;
    // 2026-11-19：固定窗口在 base=0x6EC4E6D000 的进程里会否掉一切 → 改按 /proc/self/maps
    return (a & 0x3) == 0 && pladdr::readable(p, 4);
}

float *aabbOf(void *actor) {
    if (!actor) return nullptr;
    void *raw = *reinterpret_cast<void **>(static_cast<unsigned char *>(actor) + kActorAabb);
    if (!sanePointer(raw)) return nullptr;
    float *box = reinterpret_cast<float *>(raw);
    for (int i = 0; i < 6; ++i) if (!std::isfinite(box[i])) return nullptr;
    if (!(box[3] > box[0] && box[4] > box[1] && box[5] > box[2])) return nullptr;
    if (box[3] - box[0] > 8.0f || box[4] - box[1] > 8.0f || box[5] - box[2] > 8.0f) return nullptr;
    return box;
}

// vtable[-1] → typeinfo → 名字串；返回 "<len><Name>" 形式的字符指针（如 "6Zombie"）。
const char *rttiName(void *obj) {
    if (!obj) return nullptr;
    void *vt = *reinterpret_cast<void **>(obj);
    if (!vt) return nullptr;
    void *ti = reinterpret_cast<void **>(vt)[-1];
    if (!ti) return nullptr;
    void *name = reinterpret_cast<void **>(ti)[1];
    return reinterpret_cast<const char *>(name);
}

// 去掉 Itanium 名字前面的长度数字：6Zombie → Zombie
const char *prettyName(const char *raw) {
    if (!raw) return "?";
    const char *p = raw;
    while (*p >= '0' && *p <= '9') ++p;
    return *p ? p : raw;
}


// 震动：照战斗辅助的 fireHaptic 精简版（JNI 取 Vibrator，vibrate(ms)）。
std::atomic<bool> g_haptics{true};
std::atomic<float> g_detent{0.1f};   // 档位步长（外扩与震动共用）

// ---------------------------------------------------------------------------
// 配置持久化（单一状态源，2026-11-21）
// 文件：<mod root>/hitboxtest.cfg。菜单回调与悬浮按钮拖拽都只经过 applySetting()：
// 改完全局变量立刻落盘；启动时先把存档回放一遍，再注册菜单（默认值取自存档）。
// 之前所有项都只在内存里，重进游戏全部回到硬编码默认值 —— 使用者反馈的"按钮状态重置"。
pl::cfg::Store g_cfg;
std::string g_cfgPath;

bool applySetting(const std::string &k, const std::string &v) {
    const float num = std::strtof(v.c_str(), nullptr);
    const bool flag = (v == "true" || v == "1");
    if (k == "expand" && num >= 0.0f && num <= 3.0f) g_expand.store(num);
    else if (k == "expandY" && num >= 0.0f && num <= 3.0f) g_expandY.store(num);
    else if (k == "expandPlayers") g_expandPlayers.store(flag);
    else if (k == "render") g_render.store(flag);
    else if (k == "customLabels") { g_customLabels.store(flag); r3d::setCustomLabels(flag); }
    else if (k == "range" && num >= 0.0f && num <= 192.0f) g_range.store(num);
    else if (k == "maxBoxes" && num >= 0.0f && num <= 256.0f) g_maxBoxes.store(static_cast<int>(num + 0.5f));
    else if (k == "width" && num >= 1.0f && num <= 6.0f) { g_width.store(num); r3d::setWidth(num); }
    else if (k == "occlude") { g_occlude.store(flag); r3d::setOcclude(flag); }
    else if (k == "hideBtn") g_btnHidden.store(flag);
    else if (k == "btnX" && num >= 0.0f && num <= 1000.0f) g_btnX.store(num / 1000.0f);
    else if (k == "btnY" && num >= 0.0f && num <= 1000.0f) g_btnY.store(num / 1000.0f);
    else if (k == "btnSize" && num >= 70.0f && num <= 240.0f) g_btnSize.store(num);
    else if (k == "btnOpacity" && num >= 10.0f && num <= 100.0f) g_btnOpacity.store(num);
    else if (k == "haptics") g_haptics.store(flag);
    else if (k == "detent" && num >= 0.02f && num <= 0.5f) g_detent.store(num);
    else if (k == "module:HitboxTest") g_enabled.store(flag);
    else if (k == "module:HitboxButton") g_btnModuleEnabled.store(flag);
    else return false;
    return true;
}

std::string fmtNum(float v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.2f", static_cast<double>(v));
    return b;
}

void persistSetting(const std::string &k, const std::string &v) { g_cfg.set(k, v); }

void replaySettings() {
    g_cfg.forEach([](const std::string &k, const std::string &v) {
        // 模块开关由菜单注册时的 defaultEnabled 恢复，回放阶段不能覆盖运行态。
        if (k.rfind("module:", 0) == 0) return;
        if (!applySetting(k, v)) logLine('W', "[cfg] unknown key %s", k.c_str());
    });
}

void fireHaptic(int ms) {
    if (!g_vm || !g_haptics.load(std::memory_order_relaxed)) return;
    static std::atomic<long long> last{0};
    static std::atomic<bool> busy{false};
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - last.load(std::memory_order_relaxed) < 60) return;   // 限流：最多 ~16Hz
    if (busy.exchange(true)) return;                                // 重入直接丢，绝不阻塞 UI
    last.store(now, std::memory_order_relaxed);

    JNIEnv *env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) { busy.store(false); return; }
        attached = true;
    }
    // 缓存 Vibrator 的全局引用与 vibrate(J)V 方法 id，避免每次 FindClass
    static jobject g_vib = nullptr;
    static jmethodID g_vibrate = nullptr;
    if (env->PushLocalFrame(16) == 0) {
        if (!g_vib) {
            jclass at = env->FindClass("android/app/ActivityThread");
            jmethodID cur = at ? env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;") : nullptr;
            jobject app = cur ? env->CallStaticObjectMethod(at, cur) : nullptr;
            if (app) {
                jclass ctx = env->GetObjectClass(app);
                jmethodID gs = env->GetMethodID(ctx, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
                jstring svc = env->NewStringUTF("vibrator");
                jobject vib = gs ? env->CallObjectMethod(app, gs, svc) : nullptr;
                if (vib) {
                    g_vib = env->NewGlobalRef(vib);
                    jclass vc = env->GetObjectClass(vib);
                    g_vibrate = env->GetMethodID(vc, "vibrate", "(J)V");
                }
            }
        }
        if (g_vib && g_vibrate) env->CallVoidMethod(g_vib, g_vibrate, static_cast<jlong>(ms));
        env->PopLocalFrame(nullptr);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) g_vm->DetachCurrentThread();
    busy.store(false);
}

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// 快捷按钮：按住左右滑调水平外扩、上下滑调竖直外扩、长按锁定箱子位置。
// 画在独立模块 HitboxBtn 的叠加层上（与实体名分属不同模块，互不覆盖）。
// ---------------------------------------------------------------------------
constexpr const char *kBtnModuleId = "HitboxBtn";
std::atomic<int> g_btnPointer{-1};
std::atomic<uint32_t> g_stripMask{0};   // 第 n 位 = pointerId n 需要从游戏输入里摘掉
bool g_stripActive = false;             // 摘指桥可用时不再消费触摸
float g_btnDownX = 0, g_btnDownY = 0, g_btnStartExpand = 0, g_btnStartExpandY = 0;
long long g_btnDownMs = 0;
bool g_btnMoved = false;

bool buttonRect(int &x, int &y, int &size) {
    if (g_scrW <= 0 || g_scrH <= 0) return false;
    size = static_cast<int>(g_btnSize.load(std::memory_order_relaxed));
    x = static_cast<int>(g_btnX.load(std::memory_order_relaxed) * static_cast<float>(g_scrW)) - size / 2;
    y = static_cast<int>(g_btnY.load(std::memory_order_relaxed) * static_cast<float>(g_scrH)) - size / 2;
    return true;
}

void drawButton() {
    std::vector<pl::modmenu::DrawCommand> cmds;
    if (!g_btnModuleEnabled.load(std::memory_order_relaxed) ||
        g_btnHidden.load(std::memory_order_relaxed)) {
        pl::modmenu::submitDrawCommands(kBtnModuleId, cmds);   // 显式清空，别留上一帧
        return;
    }
    int bx = 0, by = 0, bs = 0;
    if (!buttonRect(bx, by, bs)) { pl::modmenu::submitDrawCommands(kBtnModuleId, cmds); return; }
    const float alpha = std::clamp(g_btnOpacity.load(std::memory_order_relaxed) / 100.0f, 0.1f, 1.0f);
    const unsigned a8 = static_cast<unsigned>(alpha * 255.0f) << 24;
    const bool pressed = g_btnPointer.load() >= 0;

    auto pushRect = [&](float x, float y, float w, float h, unsigned c) {
        pl::modmenu::DrawCommand d{};
        d.type = pl::modmenu::DrawCommandType::RectFilled;
        d.x = x; d.y = y; d.w = w; d.h = h; d.color = c;
        cmds.push_back(d);
    };
    const float size = static_cast<float>(bs);
    const float x = static_cast<float>(bx), y = static_cast<float>(by);

    // 观感对齐战斗辅助：按下时先画一圈更大的高亮外圈，再画提亮的底板。
    if (pressed) {
        pl::modmenu::DrawCommand ring{};
        ring.type = pl::modmenu::DrawCommandType::RectFilled;
        const float grow = size * 0.10f;
        ring.x = x - grow; ring.y = y - grow;
        ring.w = size + grow * 2.0f; ring.h = size + grow * 2.0f;
        ring.x3 = size * 0.28f;          // x3 = 圆角半径
        ring.color = a8 | 0x00A5D6A7u;
        cmds.push_back(ring);
    }
    pl::modmenu::DrawCommand bg{};
    bg.type = pl::modmenu::DrawCommandType::RectFilled;
    bg.x = x; bg.y = y; bg.w = size; bg.h = size;
    bg.x3 = size * 0.24f;
    bg.color = a8 | (pressed ? 0x004CAF50u : 0x002E7D32u);
    cmds.push_back(bg);

    // 图标：仍用模组自己的 PNG（registerImage 注册的那张），按下时略放大。
    const float inset = size * (pressed ? 0.12f : 0.16f);
    pl::modmenu::DrawCommand icon{};
    icon.type = pl::modmenu::DrawCommandType::Image;
    icon.imageId = "hitbox.icon";
    icon.x = x + inset; icon.y = y + inset;
    icon.w = size - inset * 2.0f; icon.h = size - inset * 2.0f;
    icon.color = 0xFFFFFFFFu;
    cmds.push_back(icon);

    // 指示条改为紧贴图标外缘（2026-11-21 使用者要求）：横向在图标下沿、纵向在图标左侧，
    // 都贴着图标边缘走，不再压在按钮底边/飘在按钮外面。
    const float ex = std::clamp(g_expand.load(std::memory_order_relaxed) / 3.0f, 0.0f, 1.0f);
    const float ey = std::clamp(g_expandY.load(std::memory_order_relaxed) / 3.0f, 0.0f, 1.0f);
    const float iconX = x + inset, iconY = y + inset;
    const float iconW = size - inset * 2.0f, iconH = iconW;
    const float trackT = 5.0f;                 // 条厚
    const float gap = 3.0f;                    // 与图标边缘的间隙
    // 水平进度条：图标下沿外侧（黄）
    const float hbx = iconX, hby = iconY + iconH + gap;
    pushRect(hbx, hby, iconW, trackT, 0x60000000u);
    pushRect(hbx, hby, iconW * ex, trackT, 0xFFFFC030u);
    // 竖直进度条：图标左缘外侧，自下而上（青）
    const float vbx = iconX - gap - trackT, vby = iconY;
    pushRect(vbx, vby, trackT, iconH, 0x60000000u);
    pushRect(vbx, vby + iconH * (1.0f - ey), trackT, iconH * ey, 0xFF30D0FFu);

    pl::modmenu::submitDrawCommands(kBtnModuleId, cmds);
}

bool onTouch(const pl::input::TouchEvent &e) {
    if (g_btnHidden.load(std::memory_order_relaxed) ||
        !g_btnModuleEnabled.load(std::memory_order_relaxed)) return false;
    int bx = 0, by = 0, bs = 0;
    if (!buttonRect(bx, by, bs)) return false;
    const float fx = e.x, fy = e.y;
    const bool inside = fx >= bx && fx <= bx + bs && fy >= by && fy <= by + bs;

    // 多指触控（改造自旧版"只认 ACTION_DOWN"）：
    //   * POINTER_DOWN(5) 也能按住按钮 —— 一根手指转视角、另一根点按钮
    //   * POINTER_UP(6) 也能释放 —— 按钮手指不是最后一根时不会卡住
    //   * DOWN 消费（游戏不把这只手当相机），MOVE 不消费（另一根手指照常转视角）
    const int cur = g_btnPointer.load(std::memory_order_relaxed);

    switch (e.action) {
        case 0:   // ACTION_DOWN
        case 5: { // ACTION_POINTER_DOWN
            if (!inside) return false;
            if (cur >= 0) return false;   // 已有手指按住，别的指头不抢
            g_btnPointer.store(e.pointerId);
            if (e.pointerId >= 0 && e.pointerId < 32) {
                g_stripMask.fetch_or(1u << static_cast<unsigned>(e.pointerId));
            }
            g_btnDownX = fx;
            g_btnDownY = fy;
            g_btnStartExpand = g_expand.load();
            g_btnStartExpandY = g_expandY.load();
            g_btnDownMs = nowMs();
            g_btnMoved = false;
            fireHaptic(18);               // 按下反馈
            return !g_stripActive;        // 摘指桥生效时不消费，交给桥去摘
        }
        case 2: { // ACTION_MOVE
            if (cur != e.pointerId) return false;
            const float dx = fx - g_btnDownX, dy = fy - g_btnDownY;
            if (std::fabs(dx) > 6.0f || std::fabs(dy) > 6.0f) g_btnMoved = true;
            if (g_btnMoved) {
                // 档位吸附：0.1 格一档，跨档震动一次
                const float step = std::max(0.01f, g_detent.load(std::memory_order_relaxed));
                auto snap = [step](float v) {
                    const float c = std::clamp(v, 0.0f, 3.0f);
                    return std::round(c / step) * step;
                };
                const float nx = snap(g_btnStartExpand + dx / 240.0f);
                const float ny = snap(g_btnStartExpandY - dy / 240.0f);
                if (std::fabs(nx - g_expand.load()) > 0.01f ||
                    std::fabs(ny - g_expandY.load()) > 0.01f) {
                    fireHaptic(14);
                }
                g_expand.store(nx);
                g_expandY.store(ny);
            }
            return false;   // 不消费 MOVE：另一根手指仍能转视角
        }
        case 1:   // ACTION_UP
        case 6: { // ACTION_POINTER_UP
            if (cur != e.pointerId) return false;
            if (g_btnMoved) {
                // 悬浮按钮调出来的值也是配置的一部分：落盘，重进游戏保持（本次反馈的 bug）。
                persistSetting("expand", fmtNum(g_expand.load()));
                persistSetting("expandY", fmtNum(g_expandY.load()));
                logLine('I', "[cfg] saved expand=%s expandY=%s (button drag)",
                        g_cfg.get("expand", "").c_str(), g_cfg.get("expandY", "").c_str());
            }
            if (e.pointerId >= 0 && e.pointerId < 32) {
                g_stripMask.fetch_and(~(1u << static_cast<unsigned>(e.pointerId)));
            }
            g_btnPointer.store(-1);
            return !g_stripActive;
        }
        case 3: { // ACTION_CANCEL
            if (cur >= 0) {
                if (cur >= 0 && cur < 32) g_stripMask.fetch_and(~(1u << static_cast<unsigned>(cur)));
                g_btnPointer.store(-1);
            }
            return false;
        }
        default:
            return false;
    }
}

bool queryScreenSize(int &w, int &h) {
    if (!g_vm) return false;
    JNIEnv *env = nullptr;
    bool attached = false;
    const jint st = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (st == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
        attached = true;
    } else if (st != JNI_OK) {
        return false;
    }
    bool ok = false;
    do {
        jclass atCls = env->FindClass("android/app/ActivityThread");
        if (!atCls) break;
        jmethodID curApp = env->GetStaticMethodID(atCls, "currentApplication",
                                                  "()Landroid/app/Application;");
        if (!curApp) { env->DeleteLocalRef(atCls); break; }
        jobject app = env->CallStaticObjectMethod(atCls, curApp);
        if (!app) { env->DeleteLocalRef(atCls); break; }
        jclass appCls = env->GetObjectClass(app);
        jmethodID getRes = env->GetMethodID(appCls, "getResources",
                                            "()Landroid/content/res/Resources;");
        jobject res = getRes ? env->CallObjectMethod(app, getRes) : nullptr;
        if (res) {
            jclass resCls = env->GetObjectClass(res);
            jmethodID getDm = env->GetMethodID(resCls, "getDisplayMetrics",
                                               "()Landroid/util/DisplayMetrics;");
            jobject dm = getDm ? env->CallObjectMethod(res, getDm) : nullptr;
            if (dm) {
                jclass dmCls = env->GetObjectClass(dm);
                jfieldID wf = env->GetFieldID(dmCls, "widthPixels", "I");
                jfieldID hf = env->GetFieldID(dmCls, "heightPixels", "I");
                if (wf && hf) {
                    w = env->GetIntField(dm, wf);
                    h = env->GetIntField(dm, hf);
                    ok = (w > 0 && h > 0);
                }
                env->DeleteLocalRef(dmCls);
                env->DeleteLocalRef(dm);
            }
            env->DeleteLocalRef(resCls);
            env->DeleteLocalRef(res);
        }
        env->DeleteLocalRef(appCls);
        env->DeleteLocalRef(app);
        env->DeleteLocalRef(atCls);
    } while (false);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) g_vm->DetachCurrentThread();
    return ok;
}

void tickDetour(void *actor) {
    if (g_tickOriginal) g_tickOriginal(actor);
    {
        static int n = 0;
        static uint64_t lastLogged = 0;
        if (++n % 1200 == 0) {   // 约每分钟一次
            const plui::motion::Stats st = plui::motion::stats();
            if (st.calls != lastLogged) {
                lastLogged = st.calls;
                diagLine("[motion] calls=%llu stripped=%llu lastCount=%u mask=0x%x",
                         (unsigned long long)st.calls, (unsigned long long)st.stripped,
                         st.lastCount, g_stripMask.load());
            }
        }
    }
    if (!actor || !g_fetch) return;
    ++g_frame;
    // 两轴任一非零都要扩：之前只看水平值，竖直单独调时被当成"外扩关闭"整段跳过
    // （2026-11-21 使用者反馈：水平=0 时竖直怎么调都不生效）。
    const bool doExpand = g_enabled.load(std::memory_order_relaxed) &&
                          (g_expand.load(std::memory_order_relaxed) > 0.001f ||
                           g_expandY.load(std::memory_order_relaxed) > 0.001f);
    const bool doRender = g_render.load(std::memory_order_relaxed);
    if (!doExpand) {
        // 外扩关闭/归零：立刻把所有实体还原成引擎那份，别等它们离开附近列表
        restoreAllShadows();
        if (!doRender) {
            // 绘制也关了：提交一张空快照，把屏幕上已经画出来的箱子清掉
            r3d::publish(nullptr, nullptr, 0);
            return;
        }
    }

    static std::atomic<int> entered{0};
    if (entered.fetch_add(1, std::memory_order_relaxed) == 0) {
        logLine('I', "[tick] first entry actor=%p isPlayer=%d", actor,
                (g_isPlayer && g_isPlayer(actor)) ? 1 : 0);
    }

    const float rangeCfg = g_range.load(std::memory_order_relaxed);
    const float range = (rangeCfg <= 0.0f) ? 512.0f : rangeCfg;   // 0 = 不限
    const int maxBoxesCfg = g_maxBoxes.load(std::memory_order_relaxed);
    const int maxBoxes = (maxBoxesCfg <= 0) ? kMaxBoxCap : std::min(maxBoxesCfg, kMaxBoxCap);
    Vec3 extent{range, range, range};
    ActorVec vec = g_fetch(actor, &extent, 1);
    if (!vec.begin || !vec.end || vec.end < vec.begin) return;
    std::size_t n = static_cast<std::size_t>(vec.end - vec.begin);
    if (n > static_cast<std::size_t>(kMaxBoxCap)) n = static_cast<std::size_t>(kMaxBoxCap);

    if (g_scrW <= 0 && !queryScreenSize(g_scrW, g_scrH)) { g_scrW = 1080; g_scrH = 2400; }

    const float expand = g_expand.load(std::memory_order_relaxed);
    const float expandY = g_expandY.load(std::memory_order_relaxed);
    static float snap[kMaxBoxCap][6];
    static char labelText[kMaxBoxCap][40];
    int snapCount = 0;

    int touched = 0;
    for (std::size_t i = 0; i < n; ++i) {
        void *a = vec.begin[i].actor;
        if (!a || a == actor) continue;                  // 本地玩家永远不碰（会卡脚）
        const bool isPlayer = g_isPlayer && g_isPlayer(a);
        if (isPlayer && !g_expandPlayers.load(std::memory_order_relaxed)) continue;
        // 每帧重新对齐：先还原字段，才能读到引擎"当前"的组件指针与最新坐标。
        ShadowBox *slot = findShadow(a);
        if (slot && slot->real) restoreField(a, *slot);
        float *engineBox = aabbOf(a);
        if (!engineBox) {
            if (slot) dropShadow(*slot);
            continue;
        }
        if (slot && slot->real != engineBox) {
            // 引擎把组件换掉了（死亡/重生/切维度）——旧缓存就是"箱子留在原地"的来源
            if (g_logged.fetch_add(1) < 20) {
                logLine('I', "[box] actor=%p component replaced %p -> %p", a,
                        static_cast<void *>(slot->real), static_cast<void *>(engineBox));
            }
        }
        if (slot) slot->real = engineBox;

        const float *draw = engineBox;
        if (doExpand) {
            if (!slot) slot = claimShadow(a, engineBox);
            if (slot) {
                slot->real = engineBox;
                slot->lastSeen = g_frame;
                expandInto(*slot, expand, expandY);
                *reinterpret_cast<void **>(static_cast<unsigned char *>(a) + kActorAabb) =
                    slot->box;
                draw = slot->box;
                ++touched;
            } else {
                static std::atomic<int> poolWarned{0};
                if (poolWarned.fetch_add(1) < 3) {
                    logLine('W', "[box] shadow pool full (%d), actor=%p stays unexpanded",
                            kMaxShadow, a);
                }
            }
        } else if (slot) {
            dropShadow(*slot);   // 字段已在上面还原
        }
        if (doRender && snapCount < maxBoxes) {
            for (int k = 0; k < 6; ++k) snap[snapCount][k] = draw[k];
            // 名字优先用引擎的显示名（掉落物=物品名，而不是类名 ItemActor）；
            // 取不到时退回 RTTI 名。只每 tick 取一次，避免每帧分配字符串。
            if (g_displayName) {
                const std::string nm = g_displayName(a);
                std::snprintf(labelText[snapCount], sizeof(labelText[0]), "%s", nm.c_str());
            } else {
                std::snprintf(labelText[snapCount], sizeof(labelText[0]), "%s",
                              prettyName(rttiName(a)));
            }
            ++snapCount;
        }
    }
    // 回收：一段时间没再出现的实体，把字段还原并释放槽位。
    // 池子只有 128 个，不回收的话新来的实体抢不到槽位 → 表现为"有的不放大"。
    for (auto &s : g_shadow) {
        if (!s.actor) continue;
        if (g_frame - s.lastSeen <= kStaleFrames) continue;
        restoreField(s.actor, s);
        if (g_logged.fetch_add(1) < 20) {
            logLine('I', "[box] reclaimed actor=%p (idle %u frames)", s.actor,
                    g_frame - s.lastSeen);
        }
        dropShadow(s);
    }

    if (doRender && snapCount > 0) {
        r3d::setSurface(g_scrW, g_scrH);
        static char labelBuf[kMaxBoxCap][40];
        for (int i = 0; i < snapCount; ++i)
            std::snprintf(labelBuf[i], sizeof(labelBuf[i]), "%s", labelText[i]);
        r3d::publish(snap, labelBuf, snapCount);
    } else {
        // 关闭绘制 / 本帧没有目标：提交空快照。
        // 不做这一步，渲染器会一直用上一帧的快照把箱子画在原地（使用者反馈的现象）。
        r3d::publish(nullptr, nullptr, 0);
    }

    drawButton();

    static std::atomic<int> stat{0};
    if (stat.fetch_add(1, std::memory_order_relaxed) % 200 == 0) {
        // 诊断：range 是否真的生效、枚举到的最远实体有多远（判断是引擎范围限制还是我们自己的上限）
        float maxDist = 0.0f;
        const float *me = aabbOf(actor);
        const float cx = me ? (me[0] + me[3]) * 0.5f : 0.0f;
        const float cz = me ? (me[2] + me[5]) * 0.5f : 0.0f;
        for (std::size_t i = 0; i < n; ++i) {
            const float *b = aabbOf(vec.begin[i].actor);
            if (!b) continue;
            const float bx = (b[0] + b[3]) * 0.5f - cx;
            const float bz = (b[2] + b[5]) * 0.5f - cz;
            const float d = std::sqrt(bx * bx + bz * bz);
            if (d > maxDist) maxDist = d;
        }
        logLine('I', "[stat] nearby=%zu touched=%d drawn=%d range=%.0f cap=%d maxDist=%.1f", n, touched,
                snapCount, static_cast<double>(range), maxBoxes, static_cast<double>(maxDist));
    }
}

void *watchThreadMain(void *) {
    for (int i = 0; i < 200; ++i) {
        void *h = dlopen(kGameLib, RTLD_NOW | RTLD_NOLOAD);
        if (h) { dlclose(h); break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const std::uintptr_t displayAddr = pl::memory::resolveSignature(kDisplayNamePattern, kGameLib);
    g_displayName = reinterpret_cast<DisplayNameFn>(displayAddr);
    const std::uintptr_t isPlayerAddr = pl::memory::resolveSignature(kIsPlayerPattern, kGameLib);
    const std::uintptr_t fetchAddr = pl::memory::resolveSignature(kFetchNearbyPattern, kGameLib);
    g_isPlayer = reinterpret_cast<IsPlayerFn>(isPlayerAddr);
    g_fetch = reinterpret_cast<FetchFn>(fetchAddr);
    logLine((isPlayerAddr && fetchAddr) ? 'I' : 'E', "[sig] isPlayer=%p fetchNearby=%p",
            (void *)isPlayerAddr, (void *)fetchAddr);

    std::uintptr_t addr = pl::memory::resolveSignature(kNormalTickPattern, kGameLib);
    bool viaDeep = false;
    if (!addr) {
        addr = pl::memory::resolveSignature(kNormalTickDeepPattern, kGameLib);
        viaDeep = addr != 0;
        logLine(viaDeep ? 'I' : 'E', "[hook] NormalTick head anchor missed, deep anchor %s",
                viaDeep ? "hit" : "also missed");
    }
    if (!addr) { logLine('E', "[hook] NormalTick not resolved"); return nullptr; }
    const int rc = pl::memory::hook(reinterpret_cast<void *>(addr),
                                    reinterpret_cast<void *>(&tickDetour),
                                    reinterpret_cast<void **>(&g_tickOriginal));
    logLine((rc == 0 && g_tickOriginal) ? 'I' : 'E', "[hook] NormalTick rc=%d orig=%p%s", rc,
            (void *)g_tickOriginal, viaDeep ? " (deep anchor)" : "");
    // 摘指桥：让游戏看不见按钮手指，另一根手指随时能转视角（失败则退回消费策略）
    g_stripActive = plui::motion::install(&g_stripMask);
    logLine('I', "[touch] strip bridge %s (consume=%d)", g_stripActive ? "active" : "unavailable",
            g_stripActive ? 0 : 1);
    diagLine("[install] strip=%d mask=0x%x target=0x%08x", g_stripActive ? 1 : 0,
             g_stripMask.load(), plui::motion::stats().targetAddress);
    // 一次性自检：地址判据换成 maps 后，这里直接给出模块范围与两个判定的结果。
    // 2026-11-19 的静默失效就是"模块基址 0x6EC4E6D000 落在旧固定窗口外"造成的。
    {
        const std::uintptr_t b = pladdr::base(), e = pladdr::end();
        diagLine("[selfcheck] base=0x%zx end=0x%zx span=%zuMB probe=%d tickInModule=%d",
                 static_cast<std::size_t>(b), static_cast<std::size_t>(e),
                 static_cast<std::size_t>((e > b) ? ((e - b) >> 20) : 0),
                 pladdr::readable(reinterpret_cast<const void *>(b + 0x10), 4) ? 1 : 0,
                 pladdr::inModule(reinterpret_cast<const void *>(addr)) ? 1 : 0);
    }
    r3d::hook();
    return nullptr;
}

} // namespace

TestMod &TestMod::instance() {
    static TestMod mod;
    return mod;
}

bool TestMod::load(pl::mod::ModContext &context) {
    g_logPath = (context.modRootPath() / "hitboxtest.log").string();
    FILE *f = fopen(g_logPath.c_str(), "w");
    if (f) { fprintf(f, "HitboxTest v0.2 opened\n"); fclose(f); }
    g_vm = context.javaVm();
    i18n::detect(context.javaVm());
    r3d::setLogPath(g_logPath.c_str());
    pl::modmenu::registerImage("hitbox.icon", kIconRgba, kIconW, kIconH);
    pl::input::registerTouchCallback([](const pl::input::TouchEvent &e) { return onTouch(e); });
    logLine('I', "load: id=%s name=%s root=%s", context.id().c_str(), context.name().c_str(),
            context.modRootPath().string().c_str());
    // 先读存档、回放全局变量，再注册菜单（菜单默认值取自存档，界面与实际一致）。
    g_cfgPath = (context.modRootPath() / "hitboxtest.cfg").string();
    g_cfg.open(g_cfgPath);
    replaySettings();
    logLine('I', "[cfg] loaded %s", g_cfgPath.c_str());
    {
        // EntityTag 在场时默认关掉我们的自绘名字（避免两条标签叠在一起），
        // 但它只是默认值：菜单里可以再打开，两者互不影响（引擎名字牌由 EntityTag 画）。
        void *et = dlopen("libEntityTag.so", RTLD_NOW | RTLD_NOLOAD);
        const bool entityTag = et != nullptr;
        if (et) dlclose(et);
        if (g_cfg.get("customLabels", "").empty()) {
            g_cfg.set("customLabels", entityTag ? "0" : "1");   // 首次运行写默认
        }
        r3d::setCustomLabels(g_cfg.on("customLabels", !entityTag));
        logLine('I', "[label] EntityTag=%d customLabels=%d", entityTag ? 1 : 0,
                g_cfg.on("customLabels", !entityTag) ? 1 : 0);
    }
    registerMenu(context.id());
    return true;
}

bool TestMod::enable(pl::mod::ModContext &) {
    logLine('I', "enable");
    replaySettings();   // 重新启用时恢复存档里的 render/宽度等（disable 会把它们关掉）
    std::thread(watchThreadMain, nullptr).detach();
    return true;
}

bool TestMod::disable(pl::mod::ModContext &) {
    restoreAllShadows();   // 退出前把 Actor+0x230 全部指回引擎那份
    r3d::clear();   // 清掉已渲染的箱子与名字

    g_enabled.store(false);
    g_render.store(false);
    logLine('I', "disable");
    return true;
}

bool TestMod::unload(pl::mod::ModContext &) { return true; }

void TestMod::registerMenu(const std::string &modId) {
    using namespace pl::modmenu;
    ModuleBuilder builder(kModuleId, i18n::trs("碰撞箱测试", "Hitbox Test"));
    builder.modId(modId)
        .description(i18n::trs("测试用：把附近生物的碰撞箱换成扩好的影子箱，并把箱子画出来。", "Test mod: swaps nearby mob hitboxes for expanded shadow boxes and draws them."))
        .defaultEnabled(g_cfg.on("module:HitboxTest", true))
        .config("expand", i18n::trs("水平外扩(格)", "Horizontal expand"), ConfigType::SliderFloat, g_cfg.get("expand", "1.0"), "0.0", "3.0")
        .config("render", i18n::trs("绘制碰撞箱", "Draw hitboxes"), ConfigType::Toggle, g_cfg.get("render", "true"))
        .config("range", i18n::trs("渲染/作用范围(格, 0=不限)", "Range (blocks, 0=unlimited)"), ConfigType::SliderFloat, g_cfg.get("range", "20.0"), "0.0", "192.0")
        .config("maxBoxes", i18n::trs("最大渲染数量(0=不限)", "Max boxes (0=unlimited)"), ConfigType::SliderInt, g_cfg.get("maxBoxes", "64"), "0", "256")
        .config("width", i18n::trs("线宽(像素)", "Line width (px)"), ConfigType::SliderFloat, g_cfg.get("width", "2.0"), "1.0", "6.0")
        .config("occlude", i18n::trs("被方块遮挡时隐藏", "Hide behind blocks"), ConfigType::Toggle, g_cfg.get("occlude", "false"))
        .config("expandPlayers", i18n::trs("也放大其他玩家", "Expand other players"),
                ConfigType::Toggle, g_cfg.get("expandPlayers", "false"))
        .config("expandY", i18n::trs("竖直外扩(格)", "Vertical expand"), ConfigType::SliderFloat, g_cfg.get("expandY", "0.0"), "0.0", "3.0")
        .config("customLabels", i18n::trs("绘制实体名(可与 EntityTag 同时开)",
                                          "Draw entity names (works alongside EntityTag)"),
                ConfigType::Toggle, g_cfg.get("customLabels", "1"))
        .onToggle([](std::string_view, bool enabled) {
            g_enabled.store(enabled);
            persistSetting("module:HitboxTest", enabled ? "1" : "0");
            logLine('I', "[menu] enabled=%d", enabled ? 1 : 0);
        })
        .onConfigChanged([](std::string_view, std::string_view key, std::string_view value) {
            const std::string k(key), v(value);
            if (!applySetting(k, v)) return;
            persistSetting(k, v);
            logLine('I', "[menu] %s=%s", k.c_str(), v.c_str());
        });
    const bool ok = builder.registerModule();
    logLine(ok ? 'I' : 'W', "[menu] registerModule=%d", ok ? 1 : 0);

    // 按钮宿主模块（只放按钮的显示参数）
    ModuleBuilder btn(kBtnModuleId, i18n::trs("快捷按钮", "Quick Button"));
    btn.modId(modId)
        .description(i18n::trs("碰撞箱的快捷调整按钮：左右滑调水平外扩、上下滑调竖直外扩。", "Quick hitbox adjuster: drag horizontally for width, vertically for height."))
        .defaultEnabled(g_cfg.on("module:HitboxButton", true))
        .hideInHudEditor(true)
        .config("hideBtn", i18n::trs("隐藏按钮", "Hide button"), ConfigType::Toggle, g_cfg.get("hideBtn", "false"))
        .config("btnX", i18n::trs("按钮水平位置(0-1000)", "Button X (0-1000)"), ConfigType::SliderFloat, g_cfg.get("btnX", "860.0"), "0.0", "1000.0")
        .config("btnY", i18n::trs("按钮垂直位置(0-1000)", "Button Y (0-1000)"), ConfigType::SliderFloat, g_cfg.get("btnY", "620.0"), "0.0", "1000.0")
        .config("btnSize", i18n::trs("按钮大小(像素)", "Button size (px)"), ConfigType::SliderFloat, g_cfg.get("btnSize", "110.0"), "70.0", "240.0")
        .config("btnOpacity", i18n::trs("按钮不透明度", "Button opacity"), ConfigType::SliderFloat, g_cfg.get("btnOpacity", "85.0"), "10.0", "100.0")
        .config("haptics", i18n::trs("震动反馈", "Vibration"), ConfigType::Toggle, g_cfg.get("haptics", "true"))
        .config("detent", i18n::trs("档位步长(格)", "Detent step (blocks)"), ConfigType::SliderFloat, g_cfg.get("detent", "0.1"), "0.02", "0.5")
        .onToggle([](std::string_view, bool enabled) {
            g_btnModuleEnabled.store(enabled, std::memory_order_relaxed);
            persistSetting("module:HitboxButton", enabled ? "1" : "0");
            logLine('I', "[menu] button module enabled=%d", enabled ? 1 : 0);
        })
        .onConfigChanged([](std::string_view, std::string_view key, std::string_view value) {
            const std::string k(key), v(value);
            if (!applySetting(k, v)) return;
            persistSetting(k, v);
            logLine('I', "[menu] %s=%s", k.c_str(), v.c_str());
        });
    const bool btnOk = btn.registerModule();
    logLine(btnOk ? 'I' : 'W', "[menu] button module=%d", btnOk ? 1 : 0);
}

} // namespace hitboxtest
