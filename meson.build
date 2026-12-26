project(
  'featherpack',
  'c', 'cpp',
  version : '0.1.0',
  default_options : [
    'cpp_std=c++20',
    'warning_level=2',
    'buildtype=release',
    'b_lto=true',
    'b_vscrt=md',
  ],
)

Fs = import('fs')
Cpp = meson.get_compiler('cpp')
FeatherRootOpt = get_option('feather_root')
FeatherBuildOpt = get_option('feather_build')
FeatherRoot = (Fs.is_absolute(FeatherRootOpt) ? FeatherRootOpt : (meson.project_source_root() / FeatherRootOpt)).replace('\\', '/')
FeatherBuild = (Fs.is_absolute(FeatherBuildOpt) ? FeatherBuildOpt : (meson.project_source_root() / FeatherBuildOpt)).replace('\\', '/')
configure_file(
  input : 'feather-build-path.txt.in',
  output : 'feather-build-path.txt',
  configuration : {'FEATHER_BUILD': FeatherBuild},
)

if host_machine.system() == 'windows'
  add_project_arguments('/wd4251', language : 'cpp')
endif

FeatherIncArgs = [
  '-I' + FeatherRoot + '/include',
  '-I' + FeatherBuild + '/include',
  '-DFEATHER_STATIC',
  '-DFEATHERPACK_DEFAULT_MODULES_DIR="' + FeatherBuild + '/modules"',
  '-DFEATHERPACK_DEFAULT_FEATHERC="' + FeatherBuild + '/featherc.exe"',
]

FeatherLibPath = FeatherBuild + '/libfeather.a'
WinLibs = []
GuiLibs = []
if host_machine.system() == 'windows'
  WinLibs += Cpp.find_library('ws2_32', required : true)
  GuiLibs += [
    Cpp.find_library('shell32', required : true),
    Cpp.find_library('user32', required : true),
  ]
endif

ZstdDep = dependency(
  'libzstd',
  static : true,
  default_options : [
    'default_library=static',
    'bin_programs=false',
    'bin_tests=false',
    'bin_contrib=false',
  ],
  allow_fallback : true,
)

FeatherDep = declare_dependency(
  compile_args : FeatherIncArgs,
  link_args : [FeatherLibPath],
  dependencies : WinLibs + [ZstdDep],
)

CommonSources = files(
  'native/BundleFormat.cpp',
  'native/FeatherPackRuntimeModule.cpp',
  'native/NativeLoader.cpp',
)

# 1. Runtime Stub (Console subsystem)
StubConsole = executable(
  'featherpack-stub',
  files('native/StubMain.cpp') + CommonSources,
  dependencies : [FeatherDep],
  link_depends : FeatherLibPath,
  win_subsystem : 'console',
)

# 2. Runtime Stub (Windows GUI subsystem - no console window)
StubGui = executable(
  'featherpack-stub-gui',
  files('native/StubMain.cpp') + CommonSources,
  cpp_args : ['-DFEATHERPACK_GUI=1'],
  dependencies : [FeatherDep] + GuiLibs,
  link_depends : FeatherLibPath,
  win_subsystem : 'windows',
)

# 3. Native module for FeatherPack scripts: packhost.felib.dll
if host_machine.system() == 'windows'
  NativeSuffix = 'dll'
elif host_machine.system() == 'darwin'
  NativeSuffix = 'dylib'
else
  NativeSuffix = 'so'
endif
PackHostModule = shared_module(
  'packhost.felib',
  files('native/PackHostModule.cpp') + CommonSources,
  name_prefix : '',
  name_suffix : NativeSuffix,
  dependencies : [FeatherDep],
  link_depends : FeatherLibPath,
)
