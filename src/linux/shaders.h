// GLSL port of composite.metal. All coordinates are top-left based: row 0 of
// every surface, and of the pixels read back, is the top of the picture.
#pragma once
#define GLSL(...) "#version 300 es\nprecision highp float;precision highp int;\n" #__VA_ARGS__

static const char *VertexSrc = GLSL(
void main() { gl_Position = vec4(vec2((gl_VertexID << 1) & 2, gl_VertexID & 2) * 2.0 - 1.0, 0, 1); }
);

// Copy the visible part of a capture into clot's own texture, so the
// compositor gets its buffer back at once.
static const char *CopySrc = GLSL(
uniform sampler2D src; uniform vec4 crop; uniform vec2 size; uniform float opaque; out vec4 o;
void main() { o = texture(src, crop.xy + gl_FragCoord.xy / size * crop.zw); o.a = max(o.a, opaque); }
);

static const char *ReduceSrc = GLSL(
uniform sampler2D src; uniform vec2 size; out vec4 o;
void main() {
    vec2 uv = gl_FragCoord.xy / size; vec2 d = .25 / size; vec2 e = vec2(d.x, -d.y);
    o = .25 * (texture(src, uv - d) + texture(src, uv + d) + texture(src, uv - e) + texture(src, uv + e));
}
);

static const char *GaussSrc = GLSL(
uniform sampler2D src; uniform vec2 size; uniform vec2 stride; out vec4 o;
void main() {
    vec2 taps[6] = vec2[6](vec2(1.476580, .18500332), vec2(3.445530, .13601227), vec2(5.414899, .07817687),
                           vec2(7.384912, .03512782), vec2(9.355775, .01233833), vec2(11.327668, .00338721));
    vec2 uv = gl_FragCoord.xy / size;
    o = .09990836 * texture(src, uv);
    for (int i = 0; i < 6; i++) {
        vec2 d = stride * taps[i].x;
        o += taps[i].y * (texture(src, uv - d) + texture(src, uv + d));
    }
}
);

static const char *CompositeSrc = GLSL(
uniform sampler2D src; uniform sampler2D soft;
uniform vec2 size; uniform vec4 box; uniform vec4 camera; uniform vec4 pointer; uniform vec2 focus;
uniform vec4 rects[8]; uniform int blurs;
out vec4 o;
float roundedBox(vec2 p, vec2 h, float r) {
    vec2 d = abs(p) - h + r;
    return length(max(d, 0.0)) + min(max(d.x, d.y), 0.0) - r;
}
float arrow(vec2 p) {
    vec2 pts[7] = vec2[7](vec2(0, 0), vec2(1, 31), vec2(9, 23), vec2(16, 37), vec2(22, 34), vec2(15, 21), vec2(27, 20));
    float d = 1e6; bool inside = false;
    for (int i = 0, j = 6; i < 7; j = i++) {
        vec2 a = pts[j]; vec2 b = pts[i]; vec2 e = b - a; vec2 w = p - a;
        vec2 v = w - e * clamp(dot(w, e) / dot(e, e), 0.0, 1.0);
        d = min(d, dot(v, v));
        if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x) inside = !inside;
    }
    return sqrt(d) * (inside ? -1.0 : 1.0);
}
vec3 backdrop(vec2 uv, int theme) {
    if (theme == 1) return vec3(.879, .883, .89);
    float t = clamp(dot(uv, vec2(.67, -.51)) + .39, 0.0, 1.0);
    if (theme == 2) {
        vec3 c = mix(vec3(.17, .18, .47), vec3(.61, .50, .92), smoothstep(.0, .73, t));
        return mix(c, vec3(1, .70, .53), smoothstep(.47, 1.14, t + uv.y * .19));
    }
    float u = length((uv - vec2(.74, -.32)) * vec2(1.05, .82));
    vec3 c = mix(vec3(.079, .009, .033), vec3(.94, .077, .153), 1.0 - smoothstep(.15, 1.19, u));
    return c + vec3(.45, .021, .065) * (1.0 - smoothstep(0.0, .76, length(uv - vec2(.08, 1.14))));
}
void main() {
    vec2 p = gl_FragCoord.xy; vec2 b = box.zw; vec2 q = p - box.xy;
    float s = pointer.w;
    float radius = min(25.0 * s, min(b.x, b.y) * .095);
    float d = roundedBox(q - b * .5, b * .5, radius);
    vec3 col = backdrop(p / size, int(camera.w));
    float shadow = max(0.0, roundedBox(q - b * .5 - vec2(0, 20.0 * s), b * .5, radius));
    col *= 1.0 - .54 * exp(-shadow * shadow / (2.0 * 32.0 * 32.0 * s * s));
    if (d < 1.0) {
        float zoom = camera.x; vec2 pan = camera.yz;
        vec2 uv = (q / b + pan) / zoom;
        bool blur = false;
        for (int i = 0; i < blurs; i++) blur = blur || (all(greaterThanEqual(uv, rects[i].xy)) && all(lessThan(uv, rects[i].zw)));
        vec4 v = blur ? textureLod(soft, uv, 0.0) : textureLod(src, uv, 0.0);
        vec3 color = v.rgb + (1.0 - v.a) * col;
        float age = pointer.z;
        if (age >= 0.0 && age < .53) {
            float t = age / .53;
            float r = length(q - (focus * zoom - pan) * b) / s;
            float ring = 14.0 + 46.0 * (1.0 - pow(1.0 - t, 3.0));
            vec3 accent = camera.w == 0.0 ? vec3(.898, .102, .192) : vec3(.29, .48, 1);
            color = mix(color, accent, (1.0 - smoothstep(ring - 3.0, ring + 2.0, r)) * .23 * (1.0 - t));
            color = mix(color, vec3(1), (1.0 - smoothstep(1.0, 2.1, abs(r - ring + 1.6))) * (1.0 - t) * .9);
            color = mix(color, accent, (1.0 - smoothstep(1.4, 2.5, abs(r - ring))) * (1.0 - t));
        }
        vec2 m = (q - (pointer.xy * zoom - pan) * b) / s;
        if (pointer.x >= 0.0 && all(greaterThan(m, vec2(-16))) && all(lessThan(m, vec2(51, 60)))) {
            vec2 pt = m / (1.0 - .15 * exp(-max(0.0, age) * 14.0));
            float edge = arrow(pt);
            color *= 1.0 - .37 * (1.0 - smoothstep(-1.0, 8.0, arrow(pt - vec2(1.4, 3.4))));
            color = mix(color, vec3(1), 1.0 - smoothstep(1.6, 2.9, edge));
            color = mix(color, vec3(.035, .035, .045), 1.0 - smoothstep(-.8, .4, edge));
        }
        color = mix(color, vec3(1), .29 * smoothstep(-2.0 * s, -.6 * s, d));
        col = mix(col, color, 1.0 - smoothstep(-.65, .65, d));
    }
    o = vec4(col, 1);
}
);

// BT.709, limited range. Chroma is averaged over its 2x2 block.
static const char *LumaSrc = GLSL(
uniform sampler2D src; uniform vec2 size; out vec4 o;
void main() { o = vec4(dot(texture(src, gl_FragCoord.xy / size).rgb, vec3(.182586, .614231, .062007)) + .062745); }
);
static const char *ChromaSrc = GLSL(
uniform sampler2D src; uniform vec2 size; out vec4 o;
void main() {
    vec3 c = texture(src, gl_FragCoord.xy / size).rgb;
    o = vec4(dot(c, vec3(-.100644, -.338572, .439216)) + .501961, dot(c, vec3(.439216, -.398942, -.040274)) + .501961, 0, 1);
}
);
