#version 330
// GPU upscale + contrast-adaptive sharpening for the PS2 framebuffer.
// Bilinear upscale (texture is sampled with linear filtering) followed by a
// 3x3 adaptive sharpen whose strength falls off in already high-contrast areas.
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec2 srcSize;
uniform vec2 dstSize;
out vec4 finalColor;

const float SHARPNESS = 0.6; // 0 = off, 1 = max

void main()
{
    vec2 px = 1.0 / srcSize;
    vec2 uv = fragTexCoord;
    vec3 c = texture(texture0, uv).rgb;
    vec3 n = texture(texture0, uv + vec2(0.0, -px.y)).rgb;
    vec3 s = texture(texture0, uv + vec2(0.0,  px.y)).rgb;
    vec3 e = texture(texture0, uv + vec2( px.x, 0.0)).rgb;
    vec3 w = texture(texture0, uv + vec2(-px.x, 0.0)).rgb;
    vec3 mn = min(c, min(min(n, s), min(e, w)));
    vec3 mx = max(c, max(max(n, s), max(e, w)));
    // adaptive amount: less sharpening where local contrast is already high
    vec3 amp = clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0);
    amp = sqrt(amp);
    float peak = -1.0 / mix(8.0, 5.0, SHARPNESS);
    vec3 wgt = amp * peak;
    vec3 outc = (c + (n + s + e + w) * wgt) / (1.0 + 4.0 * wgt);
    finalColor = vec4(clamp(outc, 0.0, 1.0), 1.0) * fragColor;
}
