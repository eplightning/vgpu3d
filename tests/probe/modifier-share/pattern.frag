#version 450
layout(push_constant) uniform Pattern { uint seed; };
layout(location=0) out vec4 color;
void main() {
    uint x = uint(gl_FragCoord.x), y = uint(gl_FragCoord.y);
    uvec3 rgb = uvec3(x + 17*y, 3*x + y, (x ^ y)*5) + seed;
    color = vec4(vec3(rgb & 1023u) / 1023.0, float((x+y+seed) & 3u) / 3.0);
}
