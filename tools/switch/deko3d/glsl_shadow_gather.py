"""The sun shadow's 2x2 footprints as one gather each, without the test for the map's edge (make_dk_shaders.py).

shadowCmp2D (XenosRecomp's shader_common.h) reads a footprint with one gather when it lies inside the shadow map and
with four fetches at clamped coordinates when it does not, because the shadow map's own sampler may wrap or give a
border there. The lit pixel shaders do that six times a pixel: six divergent branches, each with its bounds tests and
clamps, and everything alive in registers across them. A gather through a sampler that clamps to the edge returns
those very texels: texel i of an axis of n texels is read as min(max(i, 0), n - 1) either way, and a gather gives the
texels themselves, whatever the filter. Slot 0 of the sampler table is always such a sampler (device_pipelines.cpp,
default_sampler: linear, clamp).

The coordinate stays as it was, (footprint's first texel + 1) / size, between the four texels, half a texel from
where the choice would change. With REBLUE_SHADOW_GATHER defined (plume, bd_deko3d_shadow_gather) the pass's form is
compiled, else the text as before.
"""
import re

# spirv-cross's text of the function, the names free.
_SITE = re.compile(
    r'(?P<all>'
    r'(?P<ind>[ ]*)bool (?P<ok>_\d+);\n'
    r'[ ]*if \(all\(greaterThanEqual\((?P<base>_\d+), ivec2\(0\)\)\)\)\n'
    r'[ ]*\{\n'
    r'[ ]*(?P=ok) = all\(lessThan\(\((?P=base) \+ ivec2\(1\)\), (?P<dim>_\d+)\)\);\n'
    r'[ ]*\}\n'
    r'[ ]*else\n'
    r'[ ]*\{\n'
    r'[ ]*(?P=ok) = false;\n'
    r'[ ]*\}\n'
    r'(?P<decl>[ ]*vec4 (?P<out>_\d+);\n)'
    r'(?:[ ]*SPIRV_CROSS_BRANCH\n)?'
    r'[ ]*if \((?P=ok)\)\n'
    r'[ ]*\{\n'
    r'[ ]*(?P=out) = vec4\(textureGather\(sampler2D\(dkh\((?P<tex>[^,()]+), [^,()]+\)\), '
    r'\(vec2\((?P=base)\) \+ vec2\(1\.0\)\) / (?P<size>_\d+|vec2\((?P=dim)\))\)\.wzxy\);\n'
    r'[ ]*\}\n'
    r'[ ]*else\n'
    r'(?P<body>[ ]*\{\n(?:[^{}\n]*\n)*?[ ]*\}\n)'
    r')')


def add_shadow_gather(glsl):
    """(the shader with both forms, the number of footprints rewritten)."""
    n = 0

    def site(m):
        nonlocal n
        # The other branch must be the clamped fetches of the same texture and footprint, and give the same variable.
        body, tex = m['body'], m['tex']
        fetches = body.count('texelFetch(')
        if (fetches != 4 or body.count(f'texelFetch(sampler2D(dkh({tex}, 0u)), ') != 4
                or f"{m['dim']} - ivec2(1)" not in body or f"clamp({m['base']}, ivec2(0), " not in body
                or f"clamp({m['base']} + ivec2(1), ivec2(0), " not in body
                or not re.search(r'\b%s = vec4\(texelFetch\(' % m['out'], body)):
            return m['all']
        # A name from inside is not used outside (they are scoped to it) but the test's own name could be.
        if len(re.findall(r'\b%s\b' % m['ok'], glsl)) != len(re.findall(r'\b%s\b' % m['ok'], m['all'])):
            return m['all']
        n += 1
        return (m['decl'] + '#ifdef REBLUE_SHADOW_GATHER\n'
                + f"{m['ind']}{m['out']} = vec4(textureGather(sampler2D(dkh({tex}, 0u)), "
                  f"(vec2({m['base']}) + vec2(1.0)) / {m['size']}).wzxy);\n"
                + '#else\n' + m['all'].replace(m['decl'], '', 1) + '#endif\n')

    out = _SITE.sub(site, glsl)
    return out, n


def footprints(glsl):
    """How many footprints the text has, rewritten or not (for the build's count)."""
    return len(re.findall(r'textureGather\([^\n]*\)\.wzxy\);', glsl))
