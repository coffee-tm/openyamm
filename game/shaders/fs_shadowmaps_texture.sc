$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_texColor, 0);

// 1 when the texture holds coverage alone (a font atlas uploaded as R8): the world-space HUD quads can carry one.
uniform vec4 u_hudCoverageOnly;

void main()
{
    vec4 textureColor = texture2D(s_texColor, v_texcoord0);
    // Rebuild the white a BGRA atlas would have stored, before the cut reads .a (see fs_hud).
    textureColor = mix(textureColor, vec4(1.0, 1.0, 1.0, textureColor.x), u_hudCoverageOnly.x);
    if (textureColor.a <= 0.1)
    {
        discard;
    }

    gl_FragColor = textureColor;
}
