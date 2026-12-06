#version 450
layout(location = 0) in vec4 pos01;
layout(location = 1) in vec4 pos23;
layout(location = 2) in vec4 local01;
layout(location = 3) in vec4 local23;
layout(location = 5) out vec2 v_local;
void main() {
    const int k[6] = int[6](0, 1, 2, 2, 1, 3);
    int c = k[gl_VertexIndex];
    v_local = vec2[4](local01.xy, local01.zw, local23.xy, local23.zw)[c];
    gl_Position = vec4(vec2[4](pos01.xy, pos01.zw, pos23.xy, pos23.zw)[c], 0.0, 1.0);
}
