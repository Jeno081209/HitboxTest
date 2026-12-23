# 碰撞箱测试（Hitbox Test）v0.9.9

Minecraft 基岩版 Android（arm64-v8a）preload-native 模组。把附近生物的 AABB 换成扩好的
"影子箱"（`Actor+0x230` 指向副本），并用 2D 线段投影画出来；悬浮按钮可拖动调外扩。

## 构建

```bash
source ../../.tools/env.sh
bash build.sh --package     # 编译前对 lib/26.66 + lib/26.62 强制签名唯一性校验
```

产物 `dist/libhitboxtest.so` + `dist/碰撞箱测试_0.7.7.levipack`。

## 0.7.7（2026-11-21）

- **适配 1.26.66**：四条内联签名（NormalTick / NormalTick 深锚点 / FetchNearby / IsPlayer）
  在 26.66 上全部唯一命中；`Actor+0x230`、`Actor+0x1E0` 两个字段偏移与 26.62 逐字节相同。
- **配置持久化（新）**：`<mod root>/hitboxtest.cfg`，菜单 15 项 + 两个模块开关 +
  悬浮按钮拖出来的 `expand/expandY` 全部落盘；启动先回放再注册菜单，界面默认值取自存档。
  之前完全没有持久化，重进游戏按钮状态/外扩全部被重置。
- 实体名：默认调用引擎 `getDisplayName`（掉落物=物品名）；装 EntityTag 时自绘名默认关，
  可在菜单里打开，两者可同时画（引擎画引擎的，我们画我们的）。不要再在名字牌渲染器上挂
  观察/行为钩子——那会让 EntityTag 的控制流校验失败、它的标签直接不装。

- 拖拽只在松手时写一次盘（避免每帧写文件），写盘为临时文件 + rename。

## 0.9.4（2026-11-21）

- **帧间插值**（照 PlacePreview 的平滑思路）：绘制仍在 RenderLevel 每帧跑，但盒子位置由
  前后两次 tick 快照按 50ms 时间 alpha 插值，实体移动时不再 20Hz 抖动。
  匹配规则：同名 + 中心最近 = 同一个实体；新出现的实体不插值。
- 合并 0.9.x 的实体显示名（引擎 `getDisplayName`）与 `customLabels` 开关。

## 0.9.5（2026-11-21）

- 修「关闭名称开关后名字仍固定在屏幕上」：之前的名字提交整段被 `if (g_customLabels)` 包住，
  关掉后不再提交，启动器就保留上一帧文本。现在抽出 `submitLabels()`，**每帧必调**，
  关闭时提交空列表；线框路径的每个提前返回（材质/相机/泰森多边形为空）也会提交空标签。

## 0.9.6（2026-11-21）

- 渲染/作用范围上限 `48 → 192`（16×12 格），滑块与回放校验同步（8–192）。
- 去掉无用的 **FOV 校准**：该值只被已废弃的 2D 屏幕空间投影路径使用；
  连同 `Cam/buildCam/pushSegment/pushBoxLines`、`Vec2`、`kActorRotation`、未用的材质组签名
  一并删除（3D 线框走引擎矩阵，不需要它）。

## 0.9.7（2026-11-21）

- 单帧渲染盒子上限 `12 → 64`（`snap/labelBuf/labels` 与 Render3D 的 `Snap` 同步）。
  之前实体多时只画"最近 12 个"，看起来就像渲染距离只有十几格。
- `[stat]` 日志增加 `range=` 与 `maxDist=`（枚举到的最远实体水平距离），
  用来区分"引擎只返回了近处实体"还是"我们自己截断"。

## 0.9.8（2026-11-21）

- 「渲染/作用范围(格, 0=不限)」：0–192，0 时内部按 512 格取实体（引擎枚举本身只回已加载实体）；
- 「最大渲染数量(0=不限)」：0–256，0 时按内部上限 256 渲染；
- 影子箱池 `kMaxShadow` 128 → 256，枚举上限 96 → 256，`snap/label` 数组同步到 256；
- `[stat]` 增加 `cap=`。

## GitHub 云端构建

`Build and Release` 工作流使用 Android NDK r28c 在 GitHub Actions 上编译并打包；推送 `v*` tag 时自动创建 Release（`.levipack` + 源码 zip + SHA256SUMS）。
`ci/vendor/` 固定了构建所需的 preloader/plui SDK；`build.sh` 的本地工作区 `.tools` 布局由 `ci/prepare.sh` 在云端还原。
