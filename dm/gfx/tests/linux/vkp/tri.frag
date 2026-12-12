#version 450
// t_vk_pass.c: the colour from a uniform buffer through a descriptor set
layout(set = 0, binding = 0) uniform U { vec4 color; } u;
layout(location = 0) out vec4 o;
void main() { o = u.color; }
