$input v_texcoord0
#include "common.sh"
SAMPLER2D(s_texColor, 0);
uniform vec4 u_menuTint;
// 1 when the texture holds coverage alone (a font atlas uploaded as R8): this program draws coloured text.
uniform vec4 u_hudCoverageOnly;
void main()
{
    vec4 textureColor = texture2D(s_texColor, v_texcoord0);
    textureColor = mix(textureColor, vec4(1.0, 1.0, 1.0, textureColor.x), u_hudCoverageOnly.x);
    gl_FragColor = textureColor * u_menuTint;
}
