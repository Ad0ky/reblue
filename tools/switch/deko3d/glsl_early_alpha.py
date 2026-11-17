"""Early alpha test for chosen pixel shaders, behind REBLUE_EARLY_ALPHA (re:Blue, 2026-11-17).

XenosRecomp's pixel shaders test alpha at their very end: a pixel the test cuts out has paid for the whole shader
(the wind shader's foliage keeps 36 % of its pixels: [gpu-shaders] "pixels kept", castle street). With
REBLUE_EARLY_ALPHA defined (plume, bd_deko3d_early_alpha), main() first runs a copy of itself that only returns
whether the alpha test fails (the compiler keeps only what the alpha needs: the colour textures), and a 2x2 quad
whose four pixels all fail is discarded there. A quad with any pixel kept runs the shader as before, so no kept
pixel loses the neighbours its texture derivatives come from (uam has no demote-to-helper): every kept pixel
computes what it did, the picture is the same. Without the define the text compiles to the shader it was.

The quad test: f is 1 for a failing pixel, 0 otherwise; with fine derivatives, f == 1, dFdx(f) == 0 (the
horizontal neighbour is 1), dFdy(f) == 0 (the vertical one) and dFdy(dFdx(f)) == 0 (the other row's
horizontal difference, so the diagonal one) mean all four fail. Exact on 0 and 1.
"""
import re

TAIL = re.compile(
    r'(    vec4 (_\d+) = [^;\n]*;\n)'
    r'    SPIRV_CROSS_BRANCH\n'
    r'    if \((_\d+) != 0u\)\n'
    r'    \{\n'
    r'        if \(\(\2\.w - (\w+\([^()]*\))\) < 0\.0\)\n'
    r'        \{\n'
    r'            discard;\n'
    r'        \}\n'
    r'    \}\n'
    r'    out_var_SV_Target0 = \2;\n'
    r'\}\n')

MAIN = 'void main()\n{\n'


def add_early_alpha(glsl):
    """The shader with the early test behind REBLUE_EARLY_ALPHA, or None when its shape is not the expected one."""
    if glsl.count(MAIN) != 1 or glsl.count('discard;') != 1 or re.search(r'\breturn\b', glsl):
        return None
    start = glsl.index(MAIN) + len(MAIN)
    m = TAIL.search(glsl, start)
    if not m:
        return None
    rest = glsl[m.end():].strip()
    if rest and not all(l.startswith('//') for l in rest.split('\n')):
        return None
    body = glsl[start:m.start()] + m.group(1)
    result, spec, threshold = m.group(2), m.group(3), m.group(4)
    fn = ('#ifdef REBLUE_EARLY_ALPHA\n'
          'bool reblue_alpha_fails()\n{\n' + body +
          f'    return ({result}.w - {threshold}) < 0.0;\n'
          '}\n'
          '#endif\n\n')
    prologue = ('#ifdef REBLUE_EARLY_ALPHA\n'
                f'    if ({spec} != 0u)\n'
                '    {\n'
                '        float reblue_cut = reblue_alpha_fails() ? 1.0 : 0.0;\n'
                '        float reblue_dx = dFdxFine(reblue_cut);\n'
                '        if (reblue_cut == 1.0 && reblue_dx == 0.0 && dFdyFine(reblue_cut) == 0.0 && '
                'dFdyFine(reblue_dx) == 0.0)\n'
                '        {\n'
                '            discard;\n'
                '        }\n'
                '    }\n'
                '#endif\n')
    main_at = glsl.index(MAIN)
    return glsl[:main_at] + fn + MAIN + prologue + glsl[start:]
