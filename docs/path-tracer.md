# The path tracer

Workcell draws the arm by tracing light. The scene is built each frame from the state `armd` publishes, so what you see is what the robot reports, not an animation.

Emuru's GPU API runs vertex and fragment shaders only, with no compute, so every step is a full-screen pass (`user/shaders/`):

1. **surface**: the first hit of each pixel: position, normal, material.
2. **path**: one light path per traced pixel, with a sample of the light at each bounce. Under load only a third to three quarters of the pixels are traced in a frame.
3. **reuse**: the previous frame's light, found by reprojecting each point through the old camera and the old pose of the part it is on. When nothing moves, samples accumulate.
4. **filter**: an edge-aware blur steered by normals, depth and variance.
5. **show**: colour, exposure, and the red wedge of the agent's envelope on the floor.

`tools/shaderc` compiles the GLSL on the development machine and bakes the TGSI text VirGL takes. On an Intel UHD 620, through a virtual machine, a frame takes 20 to 50 ms at up to a megapixel.

Submitting work to the GPU returns at once. A program sleeps only if it asks for the GPU again before it has finished, so drawing leaves the processors to the control loop.
