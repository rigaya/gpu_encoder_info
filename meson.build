project('gpu_encoder_info', 'cpp', version: '0.00', default_options: ['cpp_std=c++17', 'warning_level=2'])

git = find_program('git', required: false)
git_sha = 'unknown'
if git.found()
  revision = run_command(git, '-C', meson.project_source_root(), 'rev-parse', '--short=12', 'HEAD', check: false)
  if revision.returncode() == 0
    git_sha = revision.stdout().strip()
  endif
endif
version_config = configuration_data()
version_config.set_quoted('GPU_ENCODER_INFO_VERSION', meson.project_version())
version_config.set_quoted('GPU_ENCODER_INFO_GIT_SHA', git_sha)
configure_file(output: 'build_version.h', configuration: version_config)

cpp = meson.get_compiler('cpp')
sources = ['main.cpp', 'probe_process.cpp', 'encoder_test.cpp']
deps = [dependency('threads')]
args = []
link_args = []
if host_machine.system() == 'windows'
  sources += 'inventory_windows.cpp'
  deps += [cpp.find_library('dxgi'), cpp.find_library('setupapi'), cpp.find_library('gdi32')]
  args += ['-DUNICODE', '-D_UNICODE']
else
  sources += 'inventory_linux.cpp'
  deps += cpp.find_library('dl')
  link_args += ['-static-libstdc++', '-static-libgcc']
endif

executable('gpu_encoder_info', sources, dependencies: deps, cpp_args: args, link_args: link_args, install: true)
