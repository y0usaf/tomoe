#version 450
layout(location = 0) flat in vec4 v_color;
layout(location = 2) flat in vec4 v_params;
layout(location = 3) flat in vec4 v_extra;
layout(location = 4) flat in vec2 v_size;
layout(location = 5) in vec2 v_local;
layout(location = 0) out vec4 fragment;
void main() {
    float range = v_extra.y;
    vec2 win = v_size - vec2(2.0 * range);
    float r = min(v_params.z, min(win.x, win.y) * 0.5);
    vec2 q = abs(v_local - v_size * 0.5) - (win * 0.5 - vec2(r));
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
    if (d <= -0.5 || d >= range) { fragment = vec4(0.0); return; }
    vec4 pre = vec4(v_color.rgb * v_color.a, v_color.a);
    float falloff = pow(clamp(1.0 - max(d, 0.0) / range, 0.0, 1.0), v_extra.z);
    fragment = pre * falloff * smoothstep(-0.5, 0.5, d) * v_params.x;
}
