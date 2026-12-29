"""Build the ELAN polling variant against VoodooI2CHID 6333241 and the installed bundle."""
import sys, pathlib, subprocess as sp, shutil, re, plistlib
P=pathlib.Path
root,sdk,base=map(lambda x:P(x).resolve(),sys.argv[1:])
out=P('build/elan').resolve()
out.mkdir(parents=True,exist_ok=True)
sat=root/'VoodooI2C Satellites/VoodooI2CHID'
assert sp.check_output(['git','-C',sat,'rev-parse','HEAD'],text=True).strip()=='63332412418fee744bff507acb012796c023aa82'
src=sat/'VoodooI2CHID'
bundle=out/'new/VoodooI2CHID.kext'
shutil.copytree(base,bundle,dirs_exist_ok=True)
info=plistlib.loads((base/'Contents/Info.plist').read_bytes())
ident=info['CFBundleIdentifier']
assert ident=='com.alexandred.VoodooI2CHID'
glue=P('src/phxbringup/kmod_info.c').read_text().replace('org.drip.PhxBringup',ident).replace('"1.0.0"','"'+info['CFBundleVersion']+'"')
(out/'glue.c').write_text(glue)
p=src/'VoodooI2CHIDDevice.cpp'
s=p.read_text().replace('    api->readI2C(report, hid_descriptor.wMaxInputLength);','''    if (!report) return;
    if (hid_descriptor.wMaxInputLength < 2 ||
        api->readI2C(report, hid_descriptor.wMaxInputLength) != kIOReturnSuccess) {
        IOFree(report, hid_descriptor.wMaxInputLength);
        return;
    }''').replace('if (return_size > hid_descriptor.wMaxInputLength)', 'if (return_size <= 2 || return_size > hid_descriptor.wMaxInputLength)').replace('    buffer->writeBytes(0, report + 2, return_size - 2);','''    if (!buffer) goto exit;
    buffer->writeBytes(0, report + 2, return_size - 2);''')
s=s.replace('    if (last_multi_touch_event == 0) {','''    if (hid_descriptor.wVendorID == 0x04f3 && hid_descriptor.wProductID == 0x3280) {
        AbsoluteTime last = last_multi_touch_event;
        uint64_t age = 0;
        if (last) {
            AbsoluteTime now;
            clock_get_uptime(&now);
            SUB_ABSOLUTETIME(&now, &last);
            absolutetime_to_nanoseconds(now, &age);
        }
        interrupt_simulator->setTimeoutMS(last && age < 1500000000ULL ? 2 : 8);
        return;
    }
    if (last_multi_touch_event == 0) {''')
assert s.count('0x3280')==1
(out/p.name).write_text(s)
flags=['-arch','x86_64','-mmacosx-version-min=11.0','-mkernel','-fno-builtin','-fno-common','-nostdinc','-I'+str(sdk/'Headers'),'-I'+str(src),'-DKERNEL','-DAPPLE','-DNeXT','-Os']
sp.run(['clang',*flags,'-c',out/'glue.c','-o',out/'glue.o'],check=True)
objs=[out/'glue.o']
project=(sat/'VoodooI2CHID.xcodeproj/project.pbxproj').read_text()
for name in sorted(set(re.findall(r'/\* (\w+\.cpp) in Sources \*/,',project))):
    f=out/name if name==p.name else next(src.rglob(name))
    obj=out/(name+'.o')
    sp.run(['clang++',*flags,'-std=c++17','-fapple-kext','-fno-rtti','-fno-exceptions','-c',f,'-o',obj],check=True)
    objs.append(obj)
assert len(objs)==14
sp.run(['clang++','-arch','x86_64','-mmacosx-version-min=11.0','-nostdlib','-Xlinker','-kext',*objs,'-L'+str(sdk/'Library/universal'),'-lkmodc++','-lkmod','-o',bundle/'Contents/MacOS/VoodooI2CHID'],check=True)
sp.run(['codesign','--force','--sign','-',bundle],check=True)
sp.run(['codesign','--verify','--strict',bundle],check=True)
