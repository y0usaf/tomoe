#version 450
layout(location = 0) in vec4 pos01;
layout(location = 1) in vec4 pos23;
layout(location = 2) in vec4 local01;
layout(location = 3) in vec4 local23;
layout(location = 4) in vec4 tex01;
layout(location = 5) in vec4 tex23;
layout(location = 6) in vec4 color;
layout(location = 7) in vec4 tint;
layout(location = 8) in vec4 params;
layout(location = 9) in vec4 extra;
layout(location = 10) in vec4 shape;
layout(location = 0) flat out vec4 v_color;
layout(location = 1) flat out vec4 v_tint;
layout(location = 2) flat out vec4 v_params;
layout(location = 3) flat out vec4 v_extra;
layout(location = 4) flat out vec2 v_size;
layout(location = 5) out vec2 v_local;
layout(location = 6) out vec2 v_tex;
layout(location = 7) flat out float v_program;
void main() {
    const int k[6] = int[6](0, 1, 2, 2, 1, 3);
    int c = k[gl_VertexIndex];
    v_color = color; v_tint = tint; v_params = params; v_extra = extra;
    v_size = shape.xy; v_program = shape.z;
    v_local = vec2[4](local01.xy, local01.zw, local23.xy, local23.zw)[c];
    v_tex = vec2[4](tex01.xy, tex01.zw, tex23.xy, tex23.zw)[c];
    gl_Position = vec4(vec2[4](pos01.xy, pos01.zw, pos23.xy, pos23.zw)[c], 0.0, 1.0);
}
