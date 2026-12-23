#version 460 core
/* Z-A: the half-size sun shadow pass (fragment program fe57ca4bcb0157a4), written out again with cleaner edges.
 *
 * Every input, constant and the result are the game's: 16 taps into the cascade the pixel lies in, no shadow of an
 * object on itself (the ID map), the moving cloud texture and the baked far shadows. Two things differ, because the
 * picture is shown at up to four times the size the game was made for:
 *  - The lookup is shifted along the surface to avoid self-shadowing. The game uses the bump-mapped normal, so every
 *    joint between paving stones moved the lookup and drew streaks across shadow edges. Here it is the normal of the
 *    surface itself, taken from the depth buffer, where that agrees with the bump-mapped one.
 *  - Each tap blends the four shadow map texels around it instead of taking one, so edges have no steps.
 *
 * Compile: glslangValidator -V --target-env spirv1.3 -S frag fe57ca4bcb0157a4.frag -o fe57ca4bcb0157a4.spv */

layout (set = 0, binding = 0, std140) uniform Support {
    uint alpha_test;
    uint is_bgra[8];
    vec4 viewport_inverse;
    vec4 viewport_size;
    int frag_scale_count;
    float render_scale[73];
    ivec4 tfe_offset;
    int tfe_vertex_count;
} support;
layout (set = 0, binding = 22, std140) uniform C3 { vec4 data[4096]; } c3;
layout (set = 0, binding = 25, std140) uniform C6 { vec4 data[4096]; } c6;   /* world to shadow map, per cascade */
layout (set = 0, binding = 24, std140) uniform C5 { vec4 data[4096]; } c5;   /* 12-15 screen to world, 19 camera */
layout (set = 0, binding = 20, std140) uniform C1 { vec4 data[4096]; } c1;   /* the compiler's constants */
layout (set = 0, binding = 23, std140) uniform C4 { vec4 data[4096]; } c4;   /* 0 light direction */

layout (set = 2, binding = 128) uniform sampler2D half_depth;
layout (set = 2, binding = 129) uniform sampler2D normals;
layout (set = 2, binding = 130) uniform sampler2D materials;
layout (set = 2, binding = 131) uniform sampler2D stencil;
layout (set = 2, binding = 132) uniform sampler2D clouds;
layout (set = 2, binding = 133) uniform sampler2DArray shadow_map;
layout (set = 2, binding = 134) uniform sampler2DArray shadow_ids;
layout (set = 2, binding = 135) uniform sampler2D far_shadows;

layout (location = 0) in vec4 in_position;
layout (location = 0) out vec4 out_shadow;

int unscaled(int size, int texture_index)
{
    float scale = abs(support.render_scale[1 + texture_index]);
    return scale == 1.0 ? size : int(float(size) / scale);
}

ivec2 scaled(ivec2 at, int texture_index)
{
    float scale = support.render_scale[1 + texture_index];
    if (scale == 1.0)
        return at;
    if (scale < 0.0)
        return ivec2(vec2(at) * -scale + mod(gl_FragCoord.xy, -scale));
    return ivec2(vec2(at) * scale);
}

vec3 world(vec2 position, float depth)
{
    vec4 p = c5.data[12] * position.x + c5.data[13] * position.y + c5.data[14] * depth + c5.data[15];
    return p.xyz / p.w;
}

float sign_of(float v)
{
    return v < 0.0 ? -1.0 : 1.0;
}

/* The octahedral normal, 12 bits a component over three channels. */
vec3 unpack_normal(vec3 packed)
{
    float middle = packed.y * 15.9375;
    vec2 n = vec2(packed.x * 4080.0 + floor(middle), fract(middle) * 4096.0 + packed.z * 255.0) * c1.data[0].x - 1.0;
    n = clamp(n, -1.0, 1.0);
    float rest = -abs(n.x) - abs(n.y);
    if (rest < -1.0)
        n = vec2(sign_of(n.x) * (1.0 - abs(n.y)), sign_of(n.y) * (1.0 - abs(n.x)));
    return normalize(vec3(n, rest + 1.0));
}

/* The normal of the surface through this pixel: on each axis the neighbour nearer in depth lies on the same surface. */
vec3 surface_normal(vec2 position, vec3 centre, vec2 uv, vec2 texel, float bias)
{
    vec2 step_x = vec2(dFdx(position.x), 0.0), step_y = vec2(0.0, dFdy(position.y));
    vec3 right = world(position + step_x, texture(half_depth, uv + vec2(texel.x, 0.0), bias).x) - centre;
    vec3 left = centre - world(position - step_x, texture(half_depth, uv - vec2(texel.x, 0.0), bias).x);
    vec3 down = world(position + step_y, texture(half_depth, uv + vec2(0.0, texel.y), bias).x) - centre;
    vec3 up = centre - world(position - step_y, texture(half_depth, uv - vec2(0.0, texel.y), bias).x);
    vec3 n = cross(dot(down, down) < dot(up, up) ? down : up, dot(right, right) < dot(left, left) ? right : left);
    n *= dot(n, c5.data[19].xyz - centre) < 0.0 ? -1.0 : 1.0;
    float size = dot(n, n);
    return size > 0.0 ? n * inversesqrt(size) : vec3(0.0);
}

/* Lit by this shadow map texel? The texels of the object itself count as lit. */
float lit(ivec3 at, ivec2 last, float depth, int id, float id_range)
{
    at.xy = clamp(at.xy, ivec2(0), last);
    float occluder = texelFetch(shadow_map, at, 0).x;
    if (max(0.0, depth) >= occluder)
        return 1.0;
    return abs(depth - occluder) <= id_range && floatBitsToInt(texelFetch(shadow_ids, at, 0).x) == id ? 1.0 : 0.0;
}

float tap(vec2 at, int cascade, ivec2 last, float depth, int id, float id_range)
{
    at -= 0.5;
    vec2 blend = fract(at);
    ivec3 corner = ivec3(ivec2(floor(at)), cascade);
    float top = mix(lit(corner, last, depth, id, id_range),
                    lit(corner + ivec3(1, 0, 0), last, depth, id, id_range), blend.x);
    float bottom = mix(lit(corner + ivec3(0, 1, 0), last, depth, id, id_range),
                       lit(corner + ivec3(1, 1, 0), last, depth, id, id_range), blend.x);
    return mix(top, bottom, blend.y);
}

/* The game's 16 offsets follow each other from the second constant on. */
vec2 offset(int index)
{
    int first = 1 + 2 * index;
    return vec2(c1.data[first >> 2][first & 3], c1.data[(first + 1) >> 2][(first + 1) & 3]);
}

float cascade_shadow(vec3 at, float distance, int id, float radius, float id_range)
{
    int cascade = int(distance > c3.data[133].x) + int(distance > c3.data[133].y) + int(distance > c3.data[133].z);
    cascade = min(int(c3.data[132].w) - 1, cascade);
    int m = cascade * 4;
    vec4 p = c6.data[m] * at.x + c6.data[m + 1] * at.y + c6.data[m + 2] * at.z + c6.data[m + 3];
    p.xyz /= p.w;
    vec2 uv = p.xy * 0.5 + 0.5;
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
        return 1.0;
    uv.y = 1.0 - uv.y;
    ivec2 size = textureSize(shadow_map, 0).xy;
    float sum = 0.0;
    for (int i = 0; i < 16; ++i)
        sum += tap(uv * vec2(size) + offset(i) * radius, cascade, size - 1, p.z, id, id_range);
    sum *= 0.0625;
    if (c3.data[0x111].x > 0.0) {
        float height = clamp((at.y - c3.data[0x111].w) / c3.data[0x111].z, 0.0, 1.0);
        sum = 1.0 + (sum - 1.0) * height * height * (3.0 - 2.0 * height);
    }
    return min(exp2(log2(abs(distance / c3.data[132].x)) * c3.data[132].y) + sum, 1.0);
}

void main()
{
    vec2 pixel = gl_FragCoord.xy / support.render_scale[0];
    ivec2 depth_size = textureSize(half_depth, 0);
    vec2 texel = 1.0 / vec2(unscaled(depth_size.x, 0), unscaled(depth_size.y, 0));
    float bias = c3.data[0x11B].x;
    vec2 position = in_position.xy / in_position.w;
    float depth = texture(half_depth, pixel * texel, bias).x;
    vec3 at = world(position, depth);
    vec3 flat_normal = surface_normal(position, at, pixel * texel, texel, bias);
    if (depth == 0.0)
        discard;

    ivec2 full = ivec2(pixel * 2.0);
    vec2 material = texelFetch(materials, scaled(full, 2), 0).zw;
    uvec2 bits = uvec2(max(trunc(material * 255.0 + 0.5), 0.0));
    int kind = int(((bits.x << 8) + bits.y) >> 12 & 3u);
    if (kind == 3) {            /* receives no shadow */
        out_shadow = vec4(1.0);
        return;
    }
    vec3 normal = unpack_normal(texelFetch(normals, scaled(full, 1), 0).xyz);
    normal = normalize(mix(normal, flat_normal, smoothstep(0.35, 0.65, dot(normal, flat_normal))));
    int group = floatBitsToInt(texelFetch(stencil, scaled(full, 3), 0).x) & 7;

    vec3 to_light = -normalize(c4.data[0].xyz);
    vec3 shifted = at + normal * (c3.data[145 + group].z * (1.0 - clamp(dot(normal, to_light), 0.0, 1.0)));
    float distance = length(c5.data[19].xyz - shifted);
    float shadow = 1.0;
    if (!(c3.data[0x111].x > 0.0 && shifted.y < c3.data[0x111].w))
        shadow = cascade_shadow(shifted, distance, kind > 0 ? kind + 8 : group, c3.data[153 + group].y,
                                c3.data[145 + group].w);

    float cloud_fade = clamp((distance - c3.data[241].x) / max(c3.data[241].y - c3.data[241].x, c1.data[8].y), 0.0, 1.0);
    float cloud_strength = c3.data[242 + group].x * (1.0 - cloud_fade);
    float cloud = texture(clouds, shifted.xz * c3.data[240].xy + c3.data[240].zw, bias).x;
    shadow *= 1.0 + cloud_strength * (cloud - 1.0);

    vec4 baked = textureLod(far_shadows, (at.xz + c3.data[0x118].xy) / c3.data[0x117].w + c1.data[8].z, 0.0);
    float near = 1.0 - exp2(log2(abs(length(c5.data[19].xyz - at) / c3.data[0x117].x)) * c3.data[0x117].y);
    float far = min(dot(baked, c3.data[0x116]) + max(0.0, near), 1.0);
    out_shadow = vec4(vec3(min(1.0 + (far - 1.0) * c3.data[0x117].z, shadow)), 1.0);
}
