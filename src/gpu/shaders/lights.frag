#version 460
// All lights of the scene in one pass, in place of the sun's pixel shader (6E31337F0388ED0B). The game draws the sun, then per spot
// (679C6505A95966EF) and per point light (A2A58CC8B2938BB8) a stencil volume and one more pass that reads the same four textures
// again: the GPU waits for memory there. The renderer leaves those draws out and puts their constants into the block Lights, which
// the GPU reads after the last one is in (deko3d_backend.cpp, OpenLights). Outside its volume a light is 0 by its own falloff.
// The names follow the guest's registers: c0 direction (sun) or position, c1 colour, c2.xy falloff over the squared distance,
// c2.zw over the angle, c3 the spot's direction.
// The ambient light (6255201FC3BDEA69: a colour times the albedo; B1581472F8E5082B: a cube map inside a box) comes here too when
// nothing touched its picture before the sun (FoldAmbient); else `ambient` and count.y are 0. box: 0-2 the box's axes, 3 minus its
// half sizes (w: how far the normal leans to the centre), 4 the centre and the strength, 5-7 the rows of the cube map's rotation,
// 8 the factors of the texture 13.
layout(location = 0) in vec4 i_0;  // xy: the scene's textures, zw: the shadow mask
layout(location = 1) in vec4 i_1;  // the ray through the pixel, z = 1
layout(binding = 0) uniform sampler2D tf_0;
layout(binding = 1) uniform samplerCube cube;
layout(binding = 12) uniform sampler2D tf_12;
layout(binding = 13) uniform sampler2D tf_13;
layout(binding = 14) uniform sampler2D tf_14;
layout(binding = 15) uniform sampler2D tf_15;
layout(std140, binding = 0) uniform Consts { vec4 c[256]; };
struct Light { vec4 c0, c1, c2, c3; };
layout(std140, binding = 3) uniform Lights { uvec4 count; Light light[16]; vec4 ambient; vec4 box[9]; };
layout(location = 0) out vec4 oC_0;

vec3 p, n, r, albedo;
vec4 shine;
float gloss, spec;

// Every light clamps to 0..1 before it is added, as the blend unit did. It also makes 0 of the NaN from gloss 0 at an angle of 90 degrees.
vec3 Lit(vec3 l, vec3 color) {
  float e = exp2(gloss * log2(clamp(dot(r, l), 0.0, 1.0)));
  return clamp(color * (clamp(dot(n, l), 0.0, 1.0) * albedo + e * spec), 0.0, 1.0);
}

vec3 Box() {
  vec3 d = box[4].xyz - p;
  vec3 a = clamp(-abs(vec3(dot(d, box[0].xyz), dot(d, box[1].xyz), dot(d, box[2].xyz))) - box[3].xyz, 0.0, 1.0);
  float near = min(a.x, min(a.y, a.z)) * box[4].w;
  if (near <= 0.0) return vec3(0.0);
  vec3 m = n - normalize(d) * box[3].w;
  vec3 mirrored = textureLod(cube, vec3(dot(r, box[5].xyz), dot(r, box[6].xyz), dot(r, box[7].xyz)), shine.y * box[8].y).rgb;
  vec3 diffuse = textureLod(cube, vec3(dot(m, box[5].xyz), dot(m, box[6].xyz), dot(m, box[7].xyz)), box[8].z).rgb;
  return clamp(near * (diffuse * albedo + mirrored * (shine.w * box[8].x * shine.x * box[8].z)), 0.0, 1.0);
}

void main() {
  vec4 surface = texture(tf_14, i_0.xy);
  p = i_1.xyz * (c[230].x / (1.0 - c[230].y - texture(tf_15, i_0.xy).x));
  n = texture(tf_12, i_0.xy).xyz * 2.0 - 1.0;
  r = normalize(p);
  r -= 2.0 * dot(r, n) * n;
  albedo = surface.rgb * 2.0;
  gloss = surface.a * c[254].w;
  shine = texture(tf_13, i_0.xy);
  spec = shine.x * c[255].x;
  vec3 sum = clamp(albedo * ambient.rgb, 0.0, 1.0);
  if (count.y > 0u) sum += Box();
  sum += Lit(-c[0].xyz, c[1].rgb * texture(tf_0, i_0.zw).rgb);
  for (uint i = 0u; i < count.x; i++) {
    vec3 d = light[i].c0.xyz - p;
    float d2 = dot(d, d);
    float near = clamp(d2 * light[i].c2.x + light[i].c2.y, 0.0, 1.0);
    if (near <= 0.0) continue;
    d *= inversesqrt(d2);
    near *= clamp(dot(d, -light[i].c3.xyz) * light[i].c2.z + light[i].c2.w, 0.0, 1.0);
    if (near <= 0.0) continue;
    sum += Lit(d, light[i].c1.rgb * near);
  }
  oC_0 = vec4(sum, 0.0);
}
