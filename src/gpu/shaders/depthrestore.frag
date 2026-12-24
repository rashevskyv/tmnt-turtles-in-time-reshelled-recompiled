#version 460
// The XDK depth restore, on the host. The guest draws its saved depth texture (fetched as k_8_8_8_8: the raw
// bytes) with pixel shader 894498C723463852 into a colour target at the depth buffer's EDRAM base. The host keeps
// that texture as an R32F depth resolve image, so this shader replaces the guest's and writes the value as depth.
// The guest shader reads texel x + c[255].x or x + c[255].y by fract(i_0.z): it swaps the two 40-sample halves of
// every 80-sample EDRAM tile, because a depth buffer stores them in the other order than a colour target does.
// The host depth image has no such layout: pixel x takes texel x. The interpolated address is a whole number or
// a whole number + 0.5 at a pixel centre (the guest's half-pixel rule): both give the same texel here.
layout(location = 0) in vec4 i_0;
layout(binding = 0) uniform sampler2D tf_0;
// The guest's size of the image (1280x720), not textureSize: at 540P the host image has 3/4 of the pixels per axis and
// the address still counts guest texels. The scene behind the first 960x540 texels failed the depth test (0.123).
layout(std140, binding = 2) uniform TexSize { vec4 tsize[16]; };
void main() {
  gl_FragDepth = texture(tf_0, (floor(i_0.xy + 0.25) + 0.5) / tsize[0].xy).r;
}
