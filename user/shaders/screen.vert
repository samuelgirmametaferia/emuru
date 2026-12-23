#version 410 core
layout(location = 0) in vec2 at;
layout(location = 0) out vec2 uv;                     // (0, 0) is the first texel, the top left on screen
out gl_PerVertex { vec4 gl_Position; };
void main() {
    uv = at * 0.5 + 0.5;
    gl_Position = vec4(at, 0.0, 1.0);
}
