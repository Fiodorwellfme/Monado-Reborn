# XCDE render inventory

## Presentation

The **temporal reconstruction output** feeds the existing Vulkan presentation draw. With FSR 3.1 or FSR 4 and a fixed game-relative scale, its size comes from that scale and the scene aspect. The quality preset reduces the scene input relative to this target. The presentation draw samples the reconstructed image into the window viewport, which can be smaller or larger. Follow `output_scale` in [output_scale.c](../../runtime/nvn/output_scale.c) and `vk_present_draw` / `post_process` in [post.c](../../runtime/nvn/vulkan/post.c).
