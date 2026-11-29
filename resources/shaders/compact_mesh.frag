#version 450
#extension GL_ARB_separate_shader_objects : enable

// The lighting of XjetStudio's colored_mesh.frag (two lights and a specular
// term), with the faces lit from both sides.

layout(set = 1, binding = 10) uniform MaterialData
{
    vec4 ambientColor;
    vec4 diffuseColor;
    vec4 specularColor;
    vec4 emissiveColor;
    float shininess;
    float alphaMask;
    float alphaMaskCutoff;
} material;

layout(location = 0) in vec3 normal;
layout(location = 1) in vec3 pos;
layout(location = 2) flat in uint vcolor;

// The color a triangle's file gave it (sRGB bytes, 0xAABBGGRR; 0 for none),
// in linear light, or `fallback`.
vec3 fileColor(uint packed, vec3 fallback)
{
    if ((packed >> 24) == 0u) return fallback;
    vec3 c = vec3(packed & 0xFFu, (packed >> 8) & 0xFFu, (packed >> 16) & 0xFFu) / 255.0;
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
}

// The opacity a triangle's file gave it (the top byte of the color: 0 and 255
// are opaque, 1..254 the opacity of a see-through triangle), which the
// viewport draws in a pass of its own, blended.
float fileAlpha(uint packed)
{
    uint a = packed >> 24;
    return (a == 0u || a == 255u) ? 1.0 : float(a) / 255.0;
}

layout(location = 0) out vec4 outColor;

const float lightStrength1 = 0.25;
const vec3 lightPos1 = vec3(-1e4, 0.5e4, 1e4);
const vec3 lightPos = vec3(0, 0, 5);

void main()
{
    vec3 base = fileColor(vcolor, material.diffuseColor.xyz);
    vec3 N = normalize(normal);
    if (!gl_FrontFacing) N = -N;

    // See-through surfaces are more opaque where they turn away from the viewer
    // (a Fresnel term, as in "X-ray" shading): the silhouette and the creases
    // show the shape, and the middle of a face lets the parts behind it through.
    float alpha = material.diffuseColor.w * fileAlpha(vcolor);
    float facing = abs(dot(N, -normalize(pos)));
    alpha = alpha + (1.0 - alpha) * pow(1.0 - facing, 3.0);

    // First light
    vec3 L = normalize(lightPos - pos);
    vec3 R = reflect(-L, N);
    vec3 V = -normalize(pos);

    float Kd = max(dot(L, N), 0.0);
    float Ks = pow(max(dot(R, V), 0.0), material.shininess) * 0.6;

    // Second light
    L = normalize(lightPos1 - pos);
    R = reflect(-L, N);
    Kd += max(dot(L, N), 0.0) * lightStrength1;
    Ks += pow(max(dot(R, V), 0.0), material.shininess) * lightStrength1;

    // The ambient light is reflected by the color too: a dark file color
    // (relative to the model's) must not be lifted to a flat grey by it.
    vec3 ambient = material.ambientColor.xyz * clamp(base / max(material.diffuseColor.xyz, vec3(1e-3)), 0.0, 1.0);
    outColor = vec4(ambient
                    + base * Kd * 0.7
                    + material.specularColor.xyz * Ks * 0.02,
                    alpha);
}
