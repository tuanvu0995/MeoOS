#version 450
// The triangle of tri.c: three fixed corners, red, green and blue, turned by the angle the program pushes.
layout(push_constant) uniform Push { float angle; } push;
layout(location = 0) out vec3 color;

void main()
{
    const vec2 pos[3] = vec2[](vec2(0.0, -0.8), vec2(0.6928, 0.4), vec2(-0.6928, 0.4));
    const vec3 col[3] = vec3[](vec3(1, 0, 0), vec3(0, 1, 0), vec3(0, 0, 1));
    float c = cos(push.angle), s = sin(push.angle);
    gl_Position = vec4(mat2(c, s, -s, c) * pos[gl_VertexIndex], 0.0, 1.0);
    color = col[gl_VertexIndex];
}
