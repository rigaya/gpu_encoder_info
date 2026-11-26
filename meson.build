project('gpu_encoder_info', 'cpp', version: '0.1.0', default_options: ['cpp_std=c++17', 'warning_level=2'])

cpp = meson.get_compiler('cpp')
sources = ['main.cpp', 'probe_process.cpp', 'encoder_test.cpp']
deps = [dependency('threads')]
args = []
link_args = []
if host_machine.system() == 'windows'
  sources += 'inventory_windows.cpp'
  deps += [cpp.find_library('dxgi'), cpp.find_library('setupapi'), cpp.find_library('gdi32')]
  args += ['-DNOMINMAX', '-DUNICODE', '-D_UNICODE']
else
  sources += 'inventory_linux.cpp'
  link_args += ['-static-libstdc++', '-static-libgcc']
endif

executable('gpu_encoder_info', sources, dependencies: deps, cpp_args: args, link_args: link_args, install: true)
