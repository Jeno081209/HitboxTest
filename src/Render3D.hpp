// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#pragma once
// 3D 线框渲染：照 OreESP 的机制 —— 钩 RenderLevel，用引擎 Tessellator + MeshHelpers 提交四边形。
namespace hitboxtest::r3d {
void setLogPath(const char *path);
void setWidth(float scale);
void setCustomLabels(bool on);
void setOcclude(bool on);
void setSurface(int w, int h);
bool hook();                                       // 解析签名 + 钩 RenderLevel
void publish(const float (*boxes)[6], const char (*names)[40], int count);  // 世界坐标 AABB 快照
void clear();   // 清掉已提交的箱子快照与名字文本
} // namespace hitboxtest::r3d
