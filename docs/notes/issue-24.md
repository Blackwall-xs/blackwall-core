# Doc notes for issue 24

[[entry]]
title = CORE-E1 - Live Vulkan PSOs & Win32 Swapchain Test (Issue #24, n/vulkan-pso-swapchain-test
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 1
text <<BLACKWALL_TEXT
- [x] **CORE-E1 - Live Vulkan PSOs & Win32 Swapchain Test ([Issue #24](https://github.com/Blackwall-xs/blackwall-core/issues/24), `n/vulkan-pso-swapchain-test`):** `test_vulkan_backend` runs the console's own paths on the host device and all three stages pass there. A compute pipeline is built from SPIR-V, dispatched over two storage buffers, and its 256 results are copied back and checked value by value (`3 * input + 7`); a graphics pipeline is built from SPIR-V and drawn into an offscreen `R8G8B8A8_UNORM` target with a `D32_SFLOAT` depth attachment, and the 256 texels are read back and checked (128 written by the fragment stage, 128 left at the clear colour); and a Win32 surface plus swap chain on a hidden, non-activating `HWND` is created, acquired, transitioned, cleared with a dynamic rendering pass and presented. `VulkanBackend` gained the render pass (`CmdBeginRendering`/`CmdEndRendering`), the image to buffer readback and swap chain image transition commands, the acquire/render/present semaphores the present path needs, and surface capability, format and present support negotiation. Three specification defects found while making the graphics stage render were fixed and are now guarded at compile time: `VkGraphicsPipelineCreateInfo` was missing `pTessellationState`, which moved every member from `pViewportState` on by 8 bytes so the ICD read `layout` as `pDynamicState` and faulted inside `vkCreateGraphicsPipelines`; `VkImageViewCreateInfo` was missing `components`, which moved the view's subresource range by 16 bytes; and the colour-attachment and depth-stencil-attachment usage bits were swapped in `vulkan_translate.h`, so a colour target was created as a depth target. The draw itself produced no fragments because the vertex module's two masking steps were emitted as `OpBitwiseOr` instead of `OpBitwiseAnd`, which put all three vertices outside the clip volume. `VkPipelineDepthStencilStateCreateInfo`, the colour blend state and the compute pipeline create info were completed to the specification as well. Offsets of every structure the ICD reads are asserted with `static_assert`, so a missing or misplaced member breaks the build instead of faulting in the driver. Issue `#24` names `dxil.dll` validation for its shader stages; the shaders this stage submits are SPIR-V modules handed to the Vulkan driver, which validates and compiles them itself, so `dxil.dll` has nothing to check here. The lifter's DXIL output is still validated by `dxil.dll` in `test_shader_pipeline`. *(~15% of Phase E)*
BLACKWALL_TEXT

[[entry]]
title = Live end-to-end graphics/compute SPIR-V PSO execution & Win32 swapchain present test in test_vulkan_backend (stage CORE-E1, issue #24
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-8
order = 1
text <<BLACKWALL_TEXT
- [x] Live end-to-end graphics/compute SPIR-V PSO execution & Win32 swapchain present test in `test_vulkan_backend` (stage `CORE-E1`, issue `#24`): a compute dispatch read back value by value, a graphics pipeline drawn into an offscreen target and read back, and a hidden-window swapchain acquired, cleared with a dynamic rendering pass and presented.
BLACKWALL_TEXT
