#version 450
// Test vertex shader: the position from the vertex buffer, and the place in the window it comes to (0 to 1 from the top left),
// even over the screen, as the game's ground shadows get it.
layout(location = 0) in vec4 position;
layout(location = 0) noperspective out vec2 place;
void main() {
    gl_Position = position;
    place.x = position.x / position.w * 0.5 + 0.5;  // (one after the other, as the game's shaders do)
    place.y = position.y / position.w * -0.5 + 0.5;
}
