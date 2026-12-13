#version 450
layout(set=0, binding=0) uniform sampler2D sharedImage;
layout(location=0) out vec4 color;
void main() {
    color = texelFetch(sharedImage, ivec2(gl_FragCoord.xy), 0);
}
