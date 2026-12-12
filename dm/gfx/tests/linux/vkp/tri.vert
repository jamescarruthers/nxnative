#version 450
// t_vk_pass.c: a triangle from a vertex buffer (two floats a vertex), in the guest's memory
layout(location = 0) in vec2 pos;
void main() { gl_Position = vec4(pos, 0.0, 1.0); }
