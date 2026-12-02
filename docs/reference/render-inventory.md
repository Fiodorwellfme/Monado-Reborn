# XCDE render inventory

## Presentation

The **temporal reconstruction output** feeds the existing Vulkan presentation draw. With FSR 3.1 or FSR 4 and a fixed game-relative scale, its size comes from that scale and the scene aspect. The quality preset reduces the scene input relative to this target. The presentation draw samples the reconstructed image into the window viewport, which can be smaller or larger. Follow `output_scale` in [output_scale.c](../../runtime/nvn/output_scale.c) and `vk_present_draw` / `post_process` in [post.c](../../runtime/nvn/vulkan/post.c).
## Grass color and depth

The grass color draws use transform-feedback output in vertex stream 1
(24-byte stride) and instance records in stream 2 (56-byte stride).

| Draw | VS / FS content hashes | Capture evidence |
|---|---|---|
| 48-index instanced grass color batch | `3999c9b97be1b9bd` / `5d3a69e10eb69b04` | Monado v2 frame 9401 gains grass color between images 086 and 087 after a transform-feedback write and a `0x21` barrier. |
| 30-index grass color batch | `28a1f7dce965ef1e` / `dd86f4091aefb114` | With EQUAL depth and depth writes disabled, pass 091 fills the tufts at the good camera angle (frame 8248), while some stay dark at the bad angle (frame 10328). |
| 30-index grass depth draws | `2958029a97d16d30` / `705ab908a79a2f68` and `cd7868e8522b06e2` / `97249b66c6b0463c` | Pass 085 in both camera captures. The depth and color batches have matching instance-count distributions within each frame. |

In Linux diagnostic frame 10470, all 48 matched instance ranges agreed
between the depth and color draws. Ten color draws bound stream 1
differently from their depth counterparts. For example, the 275-instance
48-index draw uses guest range `7263f11400+384000` in both passes. The
depth draw binds that heap range directly (readback log line 1457).
Transform feedback writes 18,432 bytes at that address again (line
7680), and the color draw redirects the binding (line 7691).

Transform feedback now invalidates overlapping writer snapshots before
subsequent draws resolve their vertex bindings. Gameplay validation on
an RX 7900 XTX confirmed correct grass at the affected camera position
with DMA-BUF import and skinning hoisting both active.
