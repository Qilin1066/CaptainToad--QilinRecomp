#version 450
// Test fragment shader: the colour, and as its depth the one it was given (as many of the game's do).
layout(location = 0) in vec4 v_color;
layout(location = 0) out vec4 color;
void main() {
    gl_FragDepth = gl_FragCoord.z;
    color = vec4(v_color.rgb, 1);
}
