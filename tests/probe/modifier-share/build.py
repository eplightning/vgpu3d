#!/usr/bin/env python3
"""Build the private x64 probe against a configured Venus release tree."""
from pathlib import Path
import shlex
import subprocess as sp

here = Path(__file__).resolve().parent
root = here.parents[2]
mesa = root / 'upstream/triton/mesa'
b = root / 'out/triton-venus-build-rel'
out = root / 'out/venus-modifier-share'
out.mkdir(exist_ok=True)
dll = 'src/virtio/vulkan/vulkan_virtio.dll'
sp.run(['ninja', '-j4', dll], cwd=b, check=True)
commands = sp.check_output(['ninja', '-t', 'commands', dll], cwd=b, text=True).splitlines()
source = mesa / 'src/virtio/vulkan/vn_physical_device.c'
s = source.read_text()
ext = '      .EXT_image_drm_format_modifier = true,'
old = '#if !DETECT_OS_WINDOWS\n' + ext + '\n#endif'
assert s.count(old) == 1
(out / source.name).write_text(s.replace(old, ext))
cmd = shlex.split(next(line for line in commands if line.endswith('/vn_physical_device.c')))
obj = cmd[cmd.index('-o') + 1]
replacement = str(out / 'vn_physical_device.obj')
cmd = [x.replace(obj, replacement) for x in cmd]
cmd[-1] = str(out / source.name)
sp.run(cmd, cwd=b, check=True)
changes = {dll: str(out / 'probe.debug.dll'), obj: replacement}
cmd = shlex.split(commands[-1])
assert obj in cmd and dll in cmd
cmd = [changes.get(x, x.replace('implib=' + dll + '.a', 'implib=' + str(out / 'probe.dll.a'))) for x in cmd]
sp.run(cmd, cwd=b, check=True)
package = out / 'vgpu-modifier-share'
package.mkdir(exist_ok=True)
sp.run(['x86_64-w64-mingw32-strip', '-o', package / 'venus-modifiers.dll', changes[dll]], check=True)
for file, name in [('full.vert','vertex'), ('pattern.frag','pattern'), ('sample.frag','sampled')]:
    sp.run(['glslangValidator', '-V', here / file, '-o', out / (name + '.spv')], check=True)
    sp.run(['spirv-val', out / (name + '.spv')], check=True)
    sp.run(['glslangValidator', '-V', here / file, '--vn', name, '-o', out / (name + '.h')], check=True)
sp.run(['x86_64-w64-mingw32-g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
        '-Wno-missing-field-initializers', '-I' + str(mesa / 'include'), '-I' + str(out),
        '-static', '-s', here / 'share.cpp', '-o', package / 'Check-Share.exe'], check=True)
(package / 'Run.cmd').write_text((here / 'Run.cmd').read_text(), newline='\r\n')
with (package / 'SHA256SUMS').open('w') as log:
    sp.run(['sha256sum', 'Run.cmd', 'Check-Share.exe', 'venus-modifiers.dll'], stdout=log, cwd=package, check=True)
