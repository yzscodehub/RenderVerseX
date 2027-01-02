# 0005 按阶段组织多条渲染路径

状态：已接受，2027-01-02

## 背景

希望支持 GPU Driven、Deferred、Forward+、光追、GI 和虚拟几何。如果每种组合各写一套，代码和测试会成倍增长。

## 决定

把一帧分成固定的阶段，阶段之间只传递固定格式的数据。Deferred 是主路径，Forward+ 是轻量路径，只支持[渲染](../architecture/rendering.md)中列出的组合。

## 影响

新功能只对接数据格式，不判断路径。Forward+ 不支持虚拟几何，GI 先用探针。Unreal 的 Nanite 和 Lumen 也不支持前向渲染。
