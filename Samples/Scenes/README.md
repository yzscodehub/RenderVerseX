# 场景文件

一个 JSON 文件描述一个场景，由 `RenderVerseViewer` 显示。加场景不需要写 C++。

```
RenderVerseViewer Samples/Scenes/materials.json
RenderVerseViewer Samples/Scenes/materials.json --capture out.ppm --pipeline forward-plus
RenderVerseViewer Samples/Scenes/sponza.json --measure 600
```

写错名字会直接报错并指出位置。长度单位是米，角度单位是度。颜色写成 `"#rrggbb"`（sRGB）或三个线性数值。

| 名字 | 内容 |
|---|---|
| `title`、`shows` | 标题；这个场景检验什么，画面上应该看到什么 |
| `camera` | `position`、`target`、`fov`、`near`、`far`；`moveTo` 让相机在 `frames` 帧内直线移到新的 `position` 和 `target`，用来检验移动画面 |
| `environment` | `hdr`（贴图，会照亮场景；`maxBrightness` 压暗贴图里的太阳，避免和场景的太阳光重复），或 `color`，或 `zenith`/`horizon`/`ground`（后两种只作背景） |
| `lights` | `type` 为 `sun`（`direction`、`lux`）、`point` 或 `spot`（`position`、`lumens` 或 `candela`、`range`，聚光另有 `target`、`innerAngle`、`outerAngle`）；`color`、`shadows` |
| `settings` | `ev100`、`antialiasing`（`taa`/`fxaa`/`none`）、`bloom`、`ambientOcclusion`、`reflections`（屏幕空间反射）、`shadowDistance`、`contrast`、`saturation`；`wind` 写 `direction`（X 和 Z 方向）和 `strength`（0 到 1），只吹动 `grass` 和带有风标记的模型 |
| `materials` | 命名材质：`color`、`alpha`、`metallic`、`roughness`、`emissive`、`emissiveStrength`、`clearcoat`、`clearcoatRoughness`、`specular`、`ior`、`transmission`、`thickness`、`attenuationColor`、`attenuationDistance`、`doubleSided` |
| `water` | 水面列表，每块水平放置：`position`、`size`、`depth`（多深时到达深水颜色）、`shallowColor`、`deepColor`、`foamColor`、`absorption`（每米吸收多少光）、`roughness`、`ripples`（细小波纹）、`reflection`（1 是真实的水）、`refraction`、`foam`、`foamHeight`（浪多高时起泡沫）；`waves` 最多 8 个波：`direction`、`amplitude`、`length`、`steepness`、`speed`、`phase` |
| `rivers` | 河流列表：`points` 是 2 到 32 个 `[x, y, z, 半宽]`，沿 Z 增大的方向流，河床要自己用物体搭；`speed`（米每秒）、`color`（深水的颜色）、`position`、`yaw`（绕 Y 轴转多少度，用来改变流向） |
| `particles` | 粒子发射器列表：`position`、`rotation`、`maxParticles`、`rate`（每秒几个）、`lifetime`（最短和最长）、`spawnSize`、`velocity`、`velocitySpread`、`acceleration`、`drag`、`turbulence`、`turbulenceSize`、`stretch`（沿运动方向拉长，单位是秒）、`spin`、`sizeSpread`、`detail`（0 是光滑的球，1 是撕碎的）、`softness`（离表面多远开始变淡）、`warmup`（出现时已经过了几秒）、`seed`；`stages` 是 1 到 4 个阶段，每个写 `time`（0 到 1）、`size`、`opacity`、`color`、`emission`，阶段之间渐变。`opacity` 为 0 时只发光不遮挡，适合火焰 |
| `objects` | 基本形状，见下 |
| `models` | 要加载的 glTF 文件。可以只写文件名，也可以写 `file`、`position`、`rotation`、`scale`、`animation`（播放的动画名）；`moveTo` 让它在 `frames` 帧内直线走到新的 `position` |
| `captureFrame` | 加载完成后第几帧截图，默认 60 |

`objects` 的每一项：

- `shape`：`sphere`、`box`、`cylinder`、`plane`、`grass`（一丛草，会随风摆动），大小都是 1 米。可以给一个列表，随机选用。
- `material`：材质名，或直接写材质内容。也可以给列表。
- `position`、`rotation`、`scale`；`onGround` 让物体底部落在 `position` 的高度。
- `repeat`：`count` 和 `step` 排成阵列，以 `position` 为中心；`vary` 沿 X 方向渐变一个材质数值；`sequence` 依次取列表里的值。
- `jitter`：随机偏移 `position`、`yaw`、`scale`、`height`。同一个 `seed` 每次结果相同。

## 对场景的要求

1. 一眼看得出在检验什么。
2. 延迟和前向两条路径都能渲染。
3. 每次渲染的结果完全一致。
4. 机位固定，并加入 `Tools/captures.json`。

## 需要另外准备的模型

Bistro 有 208 MB，不在仓库里。准备好 ORCA Bistro 外景的 GLB 后运行一次：

```
python Tools/prepare_bistro.py <bistro-exterior.glb>
```

没有它的机器会跳过这个场景。
