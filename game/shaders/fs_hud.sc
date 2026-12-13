$input v_texcoord0, v_color0, v_screenspace

#include "common.sh"

SAMPLER2D(s_texColor, 0);

// 1 when the texture holds coverage alone - a font atlas uploaded as R8, one byte per texel - and 0 for the usual
// BGRA image. Set per draw from the texture's own format (GameplayUiRuntime::flushHudDrawList).
uniform vec4 u_hudCoverageOnly;

// The texture times the vertex colour. v_screenspace is the alpha cut: texels at or below it are dropped (0.1 for
// untinted images, as the textured program the HUD used before; negative for none).
void main()
{
    vec4 textureColor = texture2D(s_texColor, v_texcoord0);

    // A coverage atlas keeps the glyph's shape in .r and nothing in the other three, which the driver fills with 0
    // and 1. Rebuilding the white here - before the cut, not after - is what keeps a glyph its own shape: the cut
    // reads .a, and the constant 1.0 the driver puts there would draw every cell as a solid block.
    textureColor = mix(textureColor, vec4(1.0, 1.0, 1.0, textureColor.x), u_hudCoverageOnly.x);

    if (textureColor.a <= v_screenspace)
    {
        discard;
    }

    gl_FragColor = textureColor * v_color0;
}
