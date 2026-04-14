#version 300 es

precision mediump float;

out vec4 fragColor;
uniform float green;

void main() {
    fragColor = vec4(0.5, green, 0.0, 1.0);
}
