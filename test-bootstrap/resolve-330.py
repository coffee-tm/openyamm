from pathlib import Path
import re, sys

pat = re.compile(r'<<<<<<< HEAD\n(.*?)=======\n(.*?)>>>>>>> [^\n]+\n', re.S)

def resolve(path, handler):
    p = Path(path)
    if not p.exists():
        sys.exit(f"missing conflict file: {path}")
    s = p.read_text()
    blocks = pat.findall(s)
    if not blocks:
        sys.exit(f"no conflict blocks found in {path}")
    idx = [0]
    def repl(m):
        i = idx[0]
        idx[0] += 1
        ours, theirs = m.group(1), m.group(2)
        return handler(i, ours, theirs)
    s2 = pat.sub(repl, s)
    if '<<<<<<<' in s2 or '>>>>>>>' in s2:
        sys.exit(f"unresolved markers remain in {path}")
    p.write_text(s2)
    print(f"resolved {path} ({len(blocks)} blocks)")

def both(i, o, t):
    if o and t:
        return o.rstrip('\n') + '\n\n' + t
    return o or t

resolve('game/app/GameApplication.cpp', lambda i, o, t: t.rstrip('\n') + '\n\n' + o)
resolve('game/app/GameSession.h', both)
resolve('game/indoor/IndoorWorldRuntime.cpp', lambda i, o, t: t)
resolve('game/outdoor/OutdoorWorldRuntime.cpp', lambda i, o, t: t)
resolve('game/outdoor/OutdoorWorldRuntime.h', both)

def sprite_cpp(i, o, t):
    if i == 0:
        return o.rstrip('\n') + '\n' + t
    return ('            if (bgfx::isValid(program))\n'
            '            {\n'
            '                Engine::BgfxContext::releaseProgramHandle(program);\n'
            '            }\n')

resolve('game/render/SpriteAtlasCache.cpp', sprite_cpp)
resolve('game/render/SpriteAtlasCache.h', both)
resolve('tests/InventoryEquipRegressionTests.cpp', lambda i, o, t: t)
resolve('tests/SpellRegressionTests.cpp', lambda i, o, t: t)
