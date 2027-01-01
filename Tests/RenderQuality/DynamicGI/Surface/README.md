# G4 客厅表面命中采样

实验限定静态 Hero、2560×1440、DX12 或 Vulkan、Deferred High Direct 和固定 EV100。运行时只启用环境漫反射路径。在同一目录按关闭、开启、关闭的顺序采集，三轮使用相同的着色器和读回路径。每次都输出样例报告，核对相机、曝光、原生诊断、帧身份、射线计数和显示差异。

```powershell
$py = "$HOME/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe"
$runner = "Tests/RenderQuality/DynamicGI/Surface"
& $py -B "$runner/test_evidence.py"
& $py -B "$runner/build_surface.py" pair-host --fixed-preroll
& $py -B "$runner/controlled.py" g4-dx12 --host pair-host --backend dx12
& $py -B "$runner/controlled.py" g4-vulkan --host pair-host --backend vulkan
```

宿主产物在 `build/G4/pair-host/result.json`，各次重跑采用新标签。宿主从现有 Release 链接输入私有替换 `DiffuseGI.cpp` 和 `SampleRunner.cpp`，固定 64 帧预滚，实验局部重编译无点灯的普通 GI 程序。对照核对程序、二进制包身份和布局，保留正式着色器目录。测量有额外读回，不能直接拿来计时。完整显示检查未通过时进程返回非零，查看 `build/G4/<标签>/result.json` 中独立的 `linearControl`、`displayMatched` 和 `rawDemandAccepted`。最近一次 [DX12 和 Vulkan 对照](../../../../ArchitectureReview/SurfaceReuse.md) 保留了 Vulkan 的显示拒绝记录。

仅在模拟 tick 118 和 119 扩展原有 u778 缓冲，64 字节头部、65,536 个 112 字节记录和末尾 4 字节控制字共 7,340,100 字节。原始 48 字节照常解码。每帧还单独读回 29,491,200 字节的 RGBA16F 照度。扩展记录绑定正式帧、模拟时钟、场景、RT 准备、实例和纹理版本及完成令牌。缓冲由既有 RenderGraph 通路清零、写入和复制。原始捕获验证目标呈现帧以及紧邻的上一帧。开启记录后，捕获零样本、溢出和身份不一致都会使这次结果不合格。

抽样键由实例、三角形及 64×64 重心坐标网格组成。以固定 1/2048 比例选择键，对选中键记录全部访问。主评价对象是纹理化的、不透明 closest-hit，单列遮罩、透射、any-hit 和裁剪拒绝。基色 Mip 0 足迹保留原始采样坐标、包裹后的 texel 位置和精确插值权重。保留材质身份和未按入射方向翻转的采样法线。前一帧作为估计集，后一帧作为留出集。统计重复率、上一帧覆盖率、基色通道最大绝对差和法线角度误差。上一帧没有键时计为缺页。

结果描述选中表面键内的实际需求。相同纹理足迹可以有不同插值权重。相同几何网格可以有多个纹理足迹。该模型忽略真实调度和缓存容量，不能推断 GPU 命中率或整帧节省。它未测其它纹理槽、动态图集维护，也未缓存依赖方向的 Fresnel、透射或间接光。只有命中量与留出误差值得继续时，才需要另建无插桩的同精度缓存 A/B。
