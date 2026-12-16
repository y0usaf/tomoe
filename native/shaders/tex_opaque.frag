#version 450
layout(set = 0, binding = 0) uniform texture2D tex_image;
layout(set = 1, binding = 0) uniform sampler tex_sampler;
layout(push_constant) uniform Push { float alpha; } push;
layout(location = 5) in vec2 v_tex;
layout(location = 0) out vec4 fragment;
void main() { fragment = vec4(texture(sampler2D(tex_image, tex_sampler), v_tex).rgb, 1.0) * push.alpha; }
