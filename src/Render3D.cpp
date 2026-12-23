// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// 3D 线框渲染：机制照抄 OreESP（用户确认在其设备上验证可用）。
// 钩 RenderLevel → 取 LevelRendererPlayer 的 camPos 与 ScreenContext 的 Tessellator
// → 用引擎自己的 Tessellator 提交四边形 → MeshHelpersRenderMeshImmediately 出图。
// 全程在引擎的渲染流程内，深度/投影天然一致。

#include <pladdr.hpp>
#include "Render3D.hpp"

#include <dlfcn.h>

#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include <android/log.h>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <vector>

namespace hitboxtest::r3d {
namespace {

std::string g_logPath;
void logLine(char level, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char b[400]; vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, "HitboxTest", "%s", b);
    if (!g_logPath.empty()) {
        FILE *f = fopen(g_logPath.c_str(), "a");
        if (f) { fprintf(f, "[%c] %s\n", level, b); fclose(f); }
    }
}
// 只打一次的诊断（绘制路径上每个早退点各一条，避免每帧刷日志）
template <class... A>
void logOnce(const char *fmt, A... args) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 4) logLine('W', fmt, args...);
}

// ---- 签名（OreESP 原文）----
constexpr const char *kSigRenderLevel =
    "? ? ? D1 ? ? ? FD ? ? ? 6D ? ? ? 6D ? ? ? 6D ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? "
    "A9 ? ? ? 91 57 D0 3B D5";
constexpr const char *kSigTessellatorBegin =
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 FD 03 00 91 ? ? ? 39 ? ? ? 39 08 01 09 2A";
constexpr const char *kSigTessellatorColor =
    "? ? ? 52 ? ? ? 39 04 01 27 1E 00 08 24 1E 21 08 24 1E 42 08 24 1E 63 08 24 1E 08 00 38 1E";
constexpr const char *kSigTessellatorVertex =
    "? ? ? D1 ? ? ? FD ? ? ? 6D ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? "
    "91 5B D0 3B D5 ? ? ? F9 ? ? ? F9";
constexpr const char *kSigRenderMesh2 =
    "? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 FD 03 00 91 ? ? ? D1 57 D0 3B D5 F6 03 00 AA E0 03 "
    "01 AA ? ? ? F9 F4 03 03 AA";
constexpr const char *kSigRenderMesh1 =
    "? ? ? A9 ? ? ? F9 ? ? ? A9 ? ? ? A9 ? ? ? A9 FD 03 00 91 ? ? ? D1 58 D0 3B D5 F7 03 00 "
    "AA E0 03 01 AA ? ? ? F9 F4 03 04 AA";
// ---- 偏移（OreESP 原文）----
constexpr std::size_t kLevelRendererPlayer = 0x430;
constexpr std::size_t kLrpCamPos = 0x614;
constexpr std::size_t kLrpCamTarget = 0x620;
constexpr std::size_t kScreenContextColorHolder = 0x28;
constexpr std::size_t kScreenContextTessellator = 0xB0;
constexpr std::size_t kMaterialGroupOffset = 0x20;

// 26.62 实测：全局材质组对象。
// 取法（不是猜）：在 lib/26.62 里搜 "ui_fill_color"，唯一引用点 0x99d1f0c 的反汇编是
//   adrp x1,0x14098000 ; add x1,x1,#0xe40 ; mov x0,sp ; bl 0x117a8d2c
// 即 MaterialPtr get(HashedString) 的 sret 调用，this = 0x14098e40 → 材质组。
// 运行时再加模块基址；装载后会用 vtable[2] 是否在模块内做一次校验。
// 26.66（2026-11-21 用同一方法复核）：同一条 "ui_fill_color" 引用点 0x99D1FF0：
//   adrp x1,0x14099000 ; add x1,x1,#0x380 → this = 0x14099380。
// 两个 rva 都进候选表，运行时用 vtable 校验选中的那个（换构建不会再"材质全空"）。
constexpr std::uintptr_t kMaterialGroupRvas[] = {0x14098E40, 0x14099380};

using RenderLevelFn = void (*)(void *, void *, void *);
using TessBeginFn = void (*)(void *, void *, int, int, int);
using TessColorFn = void (*)(void *, float, float, float, float);
using TessVertexFn = void (*)(void *, float, float, float);
using RenderMeshFn = void (*)(void *, void *, void *, char *);

class HashedString {
public:
    std::uint64_t hash = 0;
    std::string value;
    mutable const HashedString *lastMatch = nullptr;
    explicit HashedString(const char *t) : hash(compute(std::string_view(t ? t : ""))), value(t ? t : "") {}
private:
    static std::uint64_t compute(std::string_view t) {
        if (t.empty()) return 0;
        std::uint64_t h = 0xCBF29CE484222325ULL;
        for (char c : t) h = static_cast<unsigned char>(c) ^ (0x100000001B3ULL * h);
        return h;
    }
};

struct MaterialPtr {
    void *p[2]{nullptr, nullptr};
    MaterialPtr() = default;
    MaterialPtr(const MaterialPtr &) = delete;
    MaterialPtr &operator=(const MaterialPtr &) = delete;
    MaterialPtr(MaterialPtr &&o) noexcept : p{o.p[0], o.p[1]} { o.p[0] = o.p[1] = nullptr; }
    MaterialPtr &operator=(MaterialPtr &&o) noexcept { p[0] = o.p[0]; p[1] = o.p[1]; o.p[0] = o.p[1] = nullptr; return *this; }
    ~MaterialPtr() { if (p[1]) { auto **vt = reinterpret_cast<void ***>(p[1]); if (vt && vt[0]) reinterpret_cast<void (*)(void *)>(vt[0])(p[1]); } }
};

bool sanePos(float x, float y, float z) {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
           std::fabs(x) < 3.0e7f && std::fabs(z) < 3.0e7f && y > -512.0f && y < 4096.0f;
}

void *readPtr(const void *base, std::size_t off) {
    if (!base) return nullptr;
    void *p = *reinterpret_cast<void *const *>(static_cast<const char *>(base) + off);
    return pladdr::readable(p) ? p : nullptr;   // maps 判定（pladdr.hpp）
}


bool inModuleRange(const void *p) {
    // 真模块范围：base..end（dlopen+dlinfo 取基址，maps 求末页），不再用固定窗口
    return pladdr::inModule(p);
}

// 26.62 上签名点用的寄存器不是 x0，照抄 OreESP 的 resolveAdrpAdd(…,8,0) 会解出 0。
// 改成：扫描 40 条指令内所有 ADRP+ADD，用"结构"校验结果——target+0x20 处的对象
// vtable 在模块内、且 vtable[2] 是模块内的代码指针——才是材质组。
std::uintptr_t findMaterialGroup(std::uintptr_t sigAddr) {
    const auto *ins = reinterpret_cast<const std::uint32_t *>(sigAddr);
    for (int i = 0; i < 40; ++i) {
        const std::uint32_t w = ins[i];
        if ((w & 0x9F000000u) != 0x90000000u) continue;   // ADRP
        const std::uint32_t rd = w & 0x1Fu;
        const auto immBits = static_cast<std::uint64_t>(((w >> 3u) & 0x1FFFFCu) | ((w >> 29u) & 3u));
        const auto imm = static_cast<std::int64_t>(immBits << 43u) >> 31u;
        const std::uintptr_t page =
            (reinterpret_cast<std::uintptr_t>(&ins[i]) & ~0xFFFULL) + static_cast<std::uintptr_t>(imm);
        for (int j = i + 1; j < 40; ++j) {
            const std::uint32_t a = ins[j];
            if ((a & 0xFF800000u) != 0x91000000u) continue;      // ADD (imm)
            if (((a >> 5u) & 0x1Fu) != rd) continue;
            std::uint32_t off = (a >> 10u) & 0xFFFu;
            if ((a & 0x400000u) != 0u) off <<= 12u;
            const std::uintptr_t target = page + off;
            const std::uintptr_t group = target + kMaterialGroupOffset;
            void **vt = *reinterpret_cast<void ***>(group);
            if (!inModuleRange(vt)) continue;
            void *fn = vt[2];
            if (!inModuleRange(fn)) continue;
            logLine('I', "[3d] group candidate target=0x%zx group=0x%zx vt[2]=%p",
                    (size_t)target, (size_t)group, fn);
            return group;
        }
    }
    return 0;
}

MaterialPtr lookupMaterial(std::uintptr_t group, const char *name) {
    MaterialPtr out;
    if (group == 0) return out;
    void **vt = *reinterpret_cast<void ***>(group);
    if (!pladdr::inModule(vt)) return out;
    void *fn = vt[2];
    if (!fn) return out;
    HashedString hs(name);
    using GetMatFn = MaterialPtr (*)(void *, const HashedString *);
    out = reinterpret_cast<GetMatFn>(fn)(reinterpret_cast<void *>(group), &hs);
    return out;
}

// 是否绘制我们自己的实体名（引擎/EntityTag 的名字牌与它互不影响，可同时开）。
std::atomic<bool> g_customLabels{true};
std::atomic<float> g_width{2.0f};
std::atomic<bool> g_occlude{false};
std::atomic<int> g_surfW{0}, g_surfH{0};
float gWidthScale() { return g_width.load(std::memory_order_relaxed); }

RenderLevelFn gOrigRender = nullptr;
void *gTessBegin = nullptr, *gTessColor = nullptr, *gTessVertex = nullptr, *gRenderMesh = nullptr;
MaterialPtr gMatDepth;   // selection_overlay：吃深度，会被方块挡住
MaterialPtr gMatNoDepth; // ui_fill_color：不吃深度
bool gHaveMat = false;
// MagicPort（libmlhost.so）在进程里时，ui_fill_color 这条"无深度 UI 材质"画不出来
// （2026-11-21 真机：与 MagicPort 同时启用时线框消失，打开"遮挡隐藏"换吃深度的材质后正常）。
// 检测到它就默认用吃深度的材质，保证线框可见。
std::atomic<bool> g_magicPort{false};
bool detectMagicPort() {
    void *h = dlopen("libmlhost.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) return false;
    dlclose(h);
    return true;
}
std::uintptr_t gGroup = 0;

// 快照
constexpr int kMaxBoxCap = 256;
struct Snap { int count; float boxes[kMaxBoxCap][6]; char names[kMaxBoxCap][40]; long long ms; };
Snap g_snap[2];
std::atomic<int> g_idx{0};

long long nowMs3d() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void publishImpl(const float (*boxes)[6], const char (*names)[40], int count) {
    const int w = 1 - g_idx.load(std::memory_order_relaxed);
    g_snap[w].ms = nowMs3d();
    g_snap[w].count = count > kMaxBoxCap ? kMaxBoxCap : count;
    for (int i = 0; i < g_snap[w].count; ++i) {
        for (int k = 0; k < 6; ++k) g_snap[w].boxes[i][k] = boxes[i][k];
        std::snprintf(g_snap[w].names[i], sizeof(g_snap[w].names[i]), "%s",
                      names && names[i] ? names[i] : "?");
    }
    g_idx.store(w, std::memory_order_release);
}

struct V3 { float x, y, z; };

void mulMat4(const float a[16], const float b[16], float out[16]) {
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            out[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] + a[1 * 4 + r] * b[c * 4 + 1] +
                             a[2 * 4 + r] * b[c * 4 + 2] + a[3 * 4 + r] * b[c * 4 + 3];
}

bool readMatrixStackTop(const void *camera, std::size_t stackOffset, float out[16]) {
    const char *stack = static_cast<const char *>(camera) + stackOffset;
    std::uint64_t start = 0, size = 0;
    std::memcpy(&start, stack + 0x20, sizeof(start));
    std::memcpy(&size, stack + 0x28, sizeof(size));
    if (size == 0 || size > 4096) return false;
    void *blocks = readPtr(stack, 0x08);
    if (!blocks) return false;
    const std::uint64_t idx = start + size - 1u;
    void *chunk = readPtr(blocks, static_cast<std::size_t>((idx >> 6u) * sizeof(void *)));
    if (!chunk) return false;
    const char *elem = static_cast<const char *>(chunk) + static_cast<std::size_t>((idx & 0x3Fu) * 64u);
    std::memcpy(out, elem, 64u);
    return std::isfinite(out[0]) && std::isfinite(out[5]) && std::isfinite(out[10]) && std::isfinite(out[15]);
}

// ---- 帧间插值（照 PlacePreview 的平滑思路：绘制在渲染线程每帧跑，
// 数据只在 tick 更新；用两次 tick 快照按时间插值，移动才不抖）----
float boxCenterDist(const float a[6], const float b[6]) {
    const float dx = (a[0] + a[3] - b[0] - b[3]) * 0.5f;
    const float dy = (a[1] + a[4] - b[1] - b[4]) * 0.5f;
    const float dz = (a[2] + a[5] - b[2] - b[5]) * 0.5f;
    return dx * dx + dy * dy + dz * dz;
}

// 名字相同 + 中心最近 = 同一个实体；找不到就沿用当前值（新出现的实体不插值）。
void buildInterpolatedSnap(Snap &out) {
    const int cur = g_idx.load(std::memory_order_acquire);
    const Snap &c = g_snap[cur];
    const Snap &p = g_snap[1 - cur];
    const long long now = nowMs3d();
    float alpha = static_cast<float>(now - c.ms) / 50.0f;   // 一个 tick = 50ms
    alpha = std::clamp(alpha, 0.0f, 1.0f);
    out.count = c.count;
    out.ms = c.ms;
    bool used[kMaxBoxCap] = {};
    for (int i = 0; i < c.count; ++i) {
        for (int k = 0; k < 6; ++k) out.boxes[i][k] = c.boxes[i][k];
        std::snprintf(out.names[i], sizeof(out.names[i]), "%s", c.names[i]);
        int best = -1;
        float bestDist = 1e30f;
        for (int j = 0; j < p.count; ++j) {
            if (used[j] || std::strcmp(p.names[j], c.names[i]) != 0) continue;
            const float d = boxCenterDist(p.boxes[j], c.boxes[i]);
            if (d < bestDist) { bestDist = d; best = j; }
        }
        if (best < 0) continue;
        used[best] = true;
        for (int k = 0; k < 6; ++k) {
            out.boxes[i][k] = p.boxes[best][k] + (c.boxes[i][k] - p.boxes[best][k]) * alpha;
        }
    }
}

// 每帧都必须提交一次（空列表也要提交），否则启动器会把上一帧的名字留在 HUD 上
// （表现为"关掉开关后名字还挂在屏幕上、跟着屏幕不动"）。
void submitLabels(const Snap &s, void *screenContext, const V3 &camPos, bool camOk) {
    static thread_local std::vector<pl::modmenu::DrawCommand> cmds;
    cmds.clear();
    if (!g_customLabels.load(std::memory_order_relaxed) || !camOk) {
        pl::modmenu::submitDrawCommands("HitboxTest",
                                        std::span<const pl::modmenu::DrawCommand>());
        return;
    }
    cmds.reserve(static_cast<std::size_t>(s.count));
    const int W = g_surfW.load(std::memory_order_relaxed);
    const int H = g_surfH.load(std::memory_order_relaxed);
    void *camera = readPtr(screenContext, 0x18);
    float viewM[16], worldM[16], projM[16];
    if (W > 0 && H > 0 && camera && readMatrixStackTop(camera, 0x00, viewM) &&
        readMatrixStackTop(camera, 0x48, worldM) && readMatrixStackTop(camera, 0x90, projM)) {
        float pv[16], mvp[16];
        mulMat4(projM, viewM, pv);
        mulMat4(pv, worldM, mvp);
        const float signY = (projM[5] < 0.0f) ? 1.0f : -1.0f;
        for (int bi = 0; bi < s.count; ++bi) {
            const float *b = s.boxes[bi];
            const float x = (b[0] + b[3]) * 0.5f - camPos.x;
            const float y = b[4] + 0.35f - camPos.y;
            const float z = (b[2] + b[5]) * 0.5f - camPos.z;
            const float cx = mvp[0] * x + mvp[4] * y + mvp[8] * z + mvp[12];
            const float cy = mvp[1] * x + mvp[5] * y + mvp[9] * z + mvp[13];
            const float cw = mvp[3] * x + mvp[7] * y + mvp[11] * z + mvp[15];
            if (cw < 0.15f) continue;
            pl::modmenu::DrawCommand d{};
            d.type = pl::modmenu::DrawCommandType::Text;
            d.x = (0.5f + 0.5f * (cx / cw)) * static_cast<float>(W);
            d.y = (0.5f + signY * 0.5f * (cy / cw)) * static_cast<float>(H);
            d.size = 15.0f;
            d.color = 0xFFFFFFFFu;
            d.text = s.names[bi];
            cmds.push_back(d);
        }
    }
    pl::modmenu::submitDrawCommands("HitboxTest", cmds);
}

void draw(void *levelRenderer, void *screenContext) {
    static Snap sInterp;
    buildInterpolatedSnap(sInterp);
    const Snap &s = sInterp;
    if (s.count <= 0) {
        // 没有快照（关闭绘制/无目标）：必须显式提交空列表，
        // 否则名字文本会一直留在启动器的 HUD 层上（使用者实测）。
        pl::modmenu::submitDrawCommands("HitboxTest",
                                        std::span<const pl::modmenu::DrawCommand>());
        return;
    }
    // 先拿到相机位置：标签和线框都用它；取不到就提交空标签并退出。
    void *lrp = readPtr(levelRenderer, kLevelRendererPlayer);
    V3 camPos{};
    bool camOk = false;
    if (lrp) {
        std::memcpy(&camPos, static_cast<const char *>(lrp) + kLrpCamPos, sizeof(camPos));
        camOk = sanePos(camPos.x, camPos.y, camPos.z);
    }
    if (!gTessBegin || !gTessColor || !gTessVertex || !gRenderMesh) {
        submitLabels(s, screenContext, camPos, camOk);
        return;
    }
    if (!gHaveMat) {
        submitLabels(s, screenContext, camPos, camOk);
        return;
    }
    // 材质选择：默认走高亮（ui_fill_color 不吃光照，夜里也亮）。
    // 只有关掉"高亮"、并打开"遮挡隐藏"时才用吃深度的 selection_box —— 它受光照，
    // 夜里会变黑，这是材质的固有属性，不是颜色写错。
    // MagicPort 可能比我们晚加载：没检测到就每 ~120 帧补探一次。
    if (!g_magicPort.load(std::memory_order_relaxed)) {
        static std::atomic<int> probe{0};
        if (probe.fetch_add(1, std::memory_order_relaxed) % 120 == 0 &&
            detectMagicPort()) {
            g_magicPort.store(true, std::memory_order_relaxed);
            logLine('I', "[3d] magicport detected late");
        }
    }
    // 默认无深度（透视）；MagicPort 在场时无深度材质不可见，强制走吃深度的材质。
    bool wantOcclude = g_occlude.load(std::memory_order_relaxed);
    if (!wantOcclude && g_magicPort.load(std::memory_order_relaxed)) wantOcclude = true;
    void *material = (wantOcclude && gMatDepth.p[1]) ? static_cast<void *>(&gMatDepth)
                                                     : static_cast<void *>(&gMatNoDepth);
    static std::atomic<int> matLogged{0};
    if (matLogged.fetch_add(1) < 2) {
        logLine('I', "[3d] material=%s (occlude=%d magicport=%d)",
                (material == &gMatDepth) ? "depth" : "nodepth", wantOcclude ? 1 : 0,
                g_magicPort.load(std::memory_order_relaxed) ? 1 : 0);
    }

    if (!lrp) {
        logOnce("[3d] skip: LevelRendererPlayer null (offset 0x%zx)", kLevelRendererPlayer);
        submitLabels(s, screenContext, camPos, false);
        return;
    }
    if (!camOk) {
        logOnce("[3d] skip: camPos insane (%.1f %.1f %.1f)", (double)camPos.x, (double)camPos.y, (double)camPos.z);
        submitLabels(s, screenContext, camPos, false);
        return;
    }
    void *tess = readPtr(screenContext, kScreenContextTessellator);
    if (!tess) {
        logOnce("[3d] skip: tessellator null (offset 0x%zx)", kScreenContextTessellator);
        submitLabels(s, screenContext, camPos, camOk);
        return;
    }
    float *colorHolder = reinterpret_cast<float *>(readPtr(screenContext, kScreenContextColorHolder));

    // 与 OreESP 的 pushRibbonSegment3D 对齐：侧向量 = dir × 视线中点方向（面向相机），
    // 近平面处按 0.12 裁剪，宽度随距离缩放。上一版用固定轴求侧向，
    // 某些角度下四边形侧对相机 → 退化成一像素，看起来就是"线条消失"。
    V3 camTgt{};
    std::memcpy(&camTgt, static_cast<const char *>(lrp) + kLrpCamTarget, sizeof(camTgt));
    float fwd[3] = {camTgt.x - camPos.x, camTgt.y - camPos.y, camTgt.z - camPos.z};
    const float fl = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    // camTargetPos 可能是 0/异常：此时**跳过近平面裁剪**，而不是用 NaN 去比较
    // （NaN 比较恒为 false，会让整盒子被当成退化四边形 → 什么都不画）。
    const bool haveFwd = std::isfinite(fl) && fl > 1e-3f;
    if (haveFwd) { fwd[0] /= fl; fwd[1] /= fl; fwd[2] /= fl; }

    const float widthScale = gWidthScale();
    constexpr float kNear = 0.12f;
    static thread_local std::vector<float> quads;
    quads.clear();
    quads.reserve(static_cast<std::size_t>(s.count) * 144u);   // 12 边 × 4 顶点 × 3 float
    static const int edges[12][2] = {{0,1},{2,3},{4,5},{6,7},{0,2},{1,3},
                                     {4,6},{5,7},{0,4},{1,5},{2,6},{3,7}};
    for (int bi = 0; bi < s.count; ++bi) {
        const float *b = s.boxes[bi];
        V3 c[8];
        for (int i = 0; i < 8; ++i) {
            c[i].x = ((i & 1) ? b[3] : b[0]) - camPos.x;
            c[i].y = ((i & 2) ? b[4] : b[1]) - camPos.y;
            c[i].z = ((i & 4) ? b[5] : b[2]) - camPos.z;
        }
        for (auto &e : edges) {
            V3 p0 = c[e[0]], p1 = c[e[1]];
            float d0 = p0.x * fwd[0] + p0.y * fwd[1] + p0.z * fwd[2];
            float d1 = p1.x * fwd[0] + p1.y * fwd[1] + p1.z * fwd[2];
            if (!haveFwd) { d0 = d1 = kNear; }
            if (d0 < kNear && d1 < kNear) continue;
            if (d0 < kNear) {
                const float den = d1 - d0;
                if (std::fabs(den) < 1e-6f) continue;
                const float t = (kNear - d0) / den;
                p0.x += (p1.x - p0.x) * t; p0.y += (p1.y - p0.y) * t; p0.z += (p1.z - p0.z) * t;
            } else if (d1 < kNear) {
                const float den = d1 - d0;
                if (std::fabs(den) < 1e-6f) continue;
                const float t = (kNear - d0) / den;
                p1.x = p0.x + (p1.x - p0.x) * t;
                p1.y = p0.y + (p1.y - p0.y) * t;
                p1.z = p0.z + (p1.z - p0.z) * t;
            }
            V3 dir{p1.x - p0.x, p1.y - p0.y, p1.z - p0.z};
            if (dir.x * dir.x + dir.y * dir.y + dir.z * dir.z < 1e-8f) continue;
            V3 mid{0.5f * (p0.x + p1.x), 0.5f * (p0.y + p1.y), 0.5f * (p0.z + p1.z)};
            const float dist = std::max(std::sqrt(mid.x * mid.x + mid.y * mid.y + mid.z * mid.z), 0.25f);
            V3 side{dir.y * mid.z - dir.z * mid.y, dir.z * mid.x - dir.x * mid.z,
                    dir.x * mid.y - dir.y * mid.x};
            float sl = std::sqrt(side.x * side.x + side.y * side.y + side.z * side.z);
            if (sl < 1e-5f) {
                side = V3{dir.y * 1.0f - dir.z * 0.0f, dir.z * 0.0f - dir.x * 1.0f, 0.0f};
                sl = std::sqrt(side.x * side.x + side.y * side.y + side.z * side.z);
                if (sl < 1e-5f) continue;
            }
            const float halfW = std::clamp(0.00155f * widthScale * dist, 0.0024f, 0.11f);
            const float sc = halfW / sl;
            side.x *= sc; side.y *= sc; side.z *= sc;
            const float v0[3] = {p0.x + side.x, p0.y + side.y, p0.z + side.z};
            const float v1[3] = {p0.x - side.x, p0.y - side.y, p0.z - side.z};
            const float v2[3] = {p1.x - side.x, p1.y - side.y, p1.z - side.z};
            const float v3[3] = {p1.x + side.x, p1.y + side.y, p1.z + side.z};
            quads.insert(quads.end(), {v0[0], v0[1], v0[2], v1[0], v1[1], v1[2],
                                       v2[0], v2[1], v2[2], v3[0], v3[1], v3[2]});
        }
    }
    if (quads.empty()) {
        submitLabels(s, screenContext, camPos, camOk);
        return;
    }

    float saved[4]{1, 1, 1, 1};
    if (colorHolder) { std::memcpy(saved, colorHolder, sizeof(saved)); colorHolder[0] = colorHolder[1] = colorHolder[2] = colorHolder[3] = 1.0f; }

    auto tessBegin = reinterpret_cast<TessBeginFn>(gTessBegin);
    auto tessColor = reinterpret_cast<TessColorFn>(gTessColor);
    auto tessVertex = reinterpret_cast<TessVertexFn>(gTessVertex);
    auto renderMesh = reinterpret_cast<RenderMeshFn>(gRenderMesh);

    tessBegin(tess, nullptr, 1 /*QuadList*/, static_cast<int>(quads.size() / 3), 0);
    for (std::size_t i = 0; i + 11 < quads.size(); i += 12) {
        tessColor(tess, 1.0f, 0.78f, 0.15f, 1.0f);
        for (int v = 0; v < 4; ++v) tessVertex(tess, quads[i + v * 3], quads[i + v * 3 + 1], quads[i + v * 3 + 2]);
    }
    char pad[0x58]{};
    renderMesh(screenContext, tess, material, pad);
    if (colorHolder) std::memcpy(colorHolder, saved, sizeof(saved));

    submitLabels(s, screenContext, camPos, camOk);   // 每帧提交，空列表也会清掉旧名字

    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 3) logLine('I', "[3d] drew %zu verts", quads.size() / 3);
}

void renderLevelDetour(void *levelRenderer, void *screenContext, void *frame) {
    if (gOrigRender) reinterpret_cast<RenderLevelFn>(gOrigRender)(levelRenderer, screenContext, frame);
    draw(levelRenderer, screenContext);
}

} // namespace

void setLogPath(const char *p) { g_logPath = p ? p : ""; }
void setWidth(float scale) { g_width.store(scale); }
void setCustomLabels(bool on) { g_customLabels.store(on); }
void setOcclude(bool on) { g_occlude.store(on); }
void setSurface(int w, int h) { g_surfW.store(w); g_surfH.store(h); }
void publish(const float (*boxes)[6], const char (*names)[40], int count) { publishImpl(boxes, names, count); }

void clear() {
    publishImpl(nullptr, nullptr, 0);
    pl::modmenu::submitDrawCommands("HitboxTest", std::span<const pl::modmenu::DrawCommand>());
}

bool hook() {
    const std::uintptr_t rl = pl::memory::resolveSignature(kSigRenderLevel, "libminecraftpe.so");
    gTessBegin = reinterpret_cast<void *>(pl::memory::resolveSignature(kSigTessellatorBegin, "libminecraftpe.so"));
    gTessColor = reinterpret_cast<void *>(pl::memory::resolveSignature(kSigTessellatorColor, "libminecraftpe.so"));
    gTessVertex = reinterpret_cast<void *>(pl::memory::resolveSignature(kSigTessellatorVertex, "libminecraftpe.so"));
    gRenderMesh = reinterpret_cast<void *>(pl::memory::resolveSignature(kSigRenderMesh2, "libminecraftpe.so"));
    if (!gRenderMesh) gRenderMesh = reinterpret_cast<void *>(pl::memory::resolveSignature(kSigRenderMesh1, "libminecraftpe.so"));
    g_magicPort.store(detectMagicPort(), std::memory_order_relaxed);
    logLine('I', "[3d] magicport=%d", g_magicPort.load(std::memory_order_relaxed) ? 1 : 0);
    // 材质组：直接用 26.62 上反汇编证实的 rva（OreESP 那套 ADRP 解码在 26.62 上不成立）
    Dl_info info{};
    if (rl && dladdr(reinterpret_cast<void *>(rl), &info) && info.dli_fbase) {
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);
        // 先按候选 rva 找，选"能真的取到材质"的那个（只看 vtable 不够：换构建后旧 rva
        // 可能落在别的全局对象上，vtable 照样合法，但 get() 拿不到材质）。
        for (const std::uintptr_t rva : kMaterialGroupRvas) {
            const std::uintptr_t cand = base + rva;
            void **vt = *reinterpret_cast<void ***>(cand);
            if (!inModuleRange(vt) || !inModuleRange(vt[2])) {
                logLine('W', "[3d] group cand rva=0x%zx rejected (vt=%p)", (size_t)rva, (void *)vt);
                continue;
            }
            gGroup = cand;
            gMatDepth = lookupMaterial(gGroup, "selection_box");
            if (!gMatDepth.p[1]) gMatDepth = lookupMaterial(gGroup, "selection_overlay");
            gMatNoDepth = lookupMaterial(gGroup, "ui_fill_color");
            const bool gotMat = (gMatDepth.p[1] != nullptr) || (gMatNoDepth.p[1] != nullptr);
            logLine(gotMat ? 'I' : 'W', "[3d] group rva=0x%zx vt=%p materials=%s", (size_t)rva,
                    (void *)vt, gotMat ? "ok" : "none");
            if (gotMat) break;
            gMatDepth = MaterialPtr{};
            gMatNoDepth = MaterialPtr{};
            gGroup = 0;
        }
        if (!gGroup) {
            const std::uintptr_t scanned = findMaterialGroup(rl);
            if (scanned) {
                gGroup = scanned;
                logLine('I', "[3d] group from RenderLevel scan =0x%zx", (size_t)gGroup);
            }
        }
    }
    logLine((rl && gTessBegin && gTessColor && gTessVertex && gRenderMesh) ? 'I' : 'E',
            "[3d] sig render=0x%zx tess=%p/%p/%p mesh=%p group=0x%zx",
            (size_t)rl, gTessBegin, gTessColor, gTessVertex, gRenderMesh, (size_t)gGroup);
    if (!rl) return false;
    const int rc = pl::memory::hook(reinterpret_cast<void *>(rl), reinterpret_cast<void *>(&renderLevelDetour),
                                    reinterpret_cast<void **>(&gOrigRender));
    logLine(rc == 0 && gOrigRender ? 'I' : 'E', "[3d] hook RenderLevel rc=%d", rc);
    gHaveMat = (gMatDepth.p[1] != nullptr) || (gMatNoDepth.p[1] != nullptr);
    logLine(gHaveMat ? 'I' : 'W', "[3d] material depth=%p nodepth=%p", gMatDepth.p[1],
            gMatNoDepth.p[1]);
    return rc == 0 && gOrigRender != nullptr;
}

} // namespace hitboxtest::r3d
