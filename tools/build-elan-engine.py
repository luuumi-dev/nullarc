"""Rebuild VoodooI2C with the native engine published only after input setup."""
import pathlib, plistlib, re, shutil, subprocess as sp, sys

P = pathlib.Path
root, sdk, base, inp = map(lambda x: P(x).resolve(), sys.argv[1:])
for repo, commit in [(root, '1b660b65a9d82965c07df7be49c9ab468fb666b9'),
                     (inp, 'd897813718c2ef9ad143b6a86240fe52dcb1693e')]:
    if sp.check_output(['git', '-C', repo, 'rev-parse', 'HEAD'], text=True).strip() != commit:
        raise ValueError(f'Unexpected revision of {repo}')
out = P('build/elan/engine').resolve()
out.mkdir(parents=True, exist_ok=True)
bundle = out / 'VoodooI2C.kext'
shutil.copytree(base, bundle, dirs_exist_ok=True)
info = plistlib.loads((base / 'Contents/Info.plist').read_bytes())
assert info['CFBundleIdentifier'] == 'com.alexandred.VoodooI2C'
assert info['CFBundleVersion'] == '2.9.1'
glue = P('src/phxbringup/kmod_info.c').read_text().replace('org.drip.PhxBringup',info['CFBundleIdentifier']).replace('"1.0.0"','"2.9.1"')
(out/'glue.c').write_text(glue)
flags = ['-arch','x86_64','-mmacosx-version-min=11.0','-mkernel','-fno-builtin','-fno-common',
         '-nostdinc','-I'+str(sdk/'Headers'),'-I'+str(inp/'VoodooInput'),'-DKERNEL','-DAPPLE','-DNeXT','-Os']
sp.run(['clang',*flags,'-c',out/'glue.c','-o',out/'glue.o'],check=True)
objs = [out/'glue.o']
project = (root/'VoodooI2C/VoodooI2C.xcodeproj/project.pbxproj').read_text()
for name in sorted(set(re.findall(r'/\* (\w+\.cpp) in Sources \*/,',project))):
    f, = root.rglob(name)
    inc = f.parent
    if name in ('VoodooI2CMultitouchEngine.cpp','VoodooI2CNativeEngine.cpp'):
        s = f.read_text()
        if name == 'VoodooI2CMultitouchEngine.cpp':
            assert s.count('    registerService();') == 1
            s = s.replace('    registerService();','    if (!metaCast("VoodooI2CNativeEngine")) registerService();')
        else:
            mark = '    stylus_check = 0;\n\n    return true;'
            assert s.count(mark)==1
            s = s.replace(mark, '    stylus_check = 0;\n    registerService();\n\n    return true;')
        f = out/name
        f.write_text(s)
    obj = out/(name+'.o')
    sp.run(['clang++',*flags,'-I'+str(inc),'-std=c++17','-fapple-kext','-fno-rtti','-fno-exceptions','-c',f,'-o',obj],check=True)
    objs.append(obj)
assert len(objs)==14
sp.run(['clang++','-arch','x86_64','-mmacosx-version-min=11.0','-nostdlib','-Xlinker','-kext',*objs,'-L'+str(sdk/'Library/universal'),'-lkmodc++','-lkmod','-o',bundle/'Contents/MacOS/VoodooI2C'],check=True)
sp.run(['codesign','--force','--sign','-',bundle],check=True)
sp.run(['codesign','--verify','--strict',bundle],check=True)
