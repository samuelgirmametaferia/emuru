#include "scene.glsl"
// What each traced pixel sees: normal, distance, which object.
void main() {
    Hit h = trace(EYE, ray(uv), FAR);
    o = vec4(pack(h.id == 0 ? vec3(0, 0, 1) : normalize(h.n)), h.t, float(h.id));
}
