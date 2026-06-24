# 动画 Opacity 归零在转场期间会丢弃冻结 partner

---
status: accepted
---

关键帧动画（ADR-0033）让每帧的 Opacity 在 `synthesise_render_plan` 里按源时间求值。
零透明度门控（`kDroppedZeroOpacity`）对**活动 clip 的采样**运行，且位置在转场块**之前**
（`render_plan_synth.cc`：先 gate，再 `active_transition`）。这沿用 ADR-0029 的既定语义：
轨道的取舍以 live sample 为准。

后果是：在一段 dissolve 期间，如果给当前活动（正出场或正入场）clip 授权一条淡出到 0 的
Opacity 曲线，整条 track 会被门控丢弃——连同那一侧冻结的 partner（`partner_opacity` /
`partner_transform` 根本到不了）。也就是说，转场窗口内某一侧的画面会随 live 侧透明度一起消失，
而不是只让 live 侧淡出、保留 partner。

## 决定

**接受现状，不改门控。** 理由：

1. 与 ADR-0029「门控看 live sample」一致；把零透明度判断挪到转场块之后、改成 per-side 门控，
   会让转场期间的取舍语义分叉，风险高于收益。
2. 这是边角用法——「在转场正中间把一侧关键帧淡到全 0」本身语义含糊（用户究竟想要 live 侧透明
   露出下层、还是连 partner 一起透明？），剪映式基础动画里并非常见诉求。
3. 记录在此是为了让未来的审查不再反复把它当作 bug 重提：它是**已知、被接受的取舍**，不是疏漏。

若将来确有「转场期间单侧淡出仍保留 partner」的真实需求，再在转场块内做 per-side 的透明度
求值与门控，并 supersede 本 ADR。
