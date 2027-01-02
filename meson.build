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
  '-DFEATHERPACK_DEFAULT_MODULES_DIR="' + FeatherBuild + '/modules"',
  '-DFEATHERPACK_DEFAULT_FEATHERC="' + FeatherBuild + '/featherc.exe"',
  '-DFEATHERPACK_DEFAULT_RUNTIME_DIR="' + FeatherBuild + '"',
  '-DFEATHERPACK_DEFAULT_ZSTD_LIB="' + (meson.current_build_dir() / 'subprojects/zstd-1.6.0/build/meson/lib/libzstd.a').replace('\\', '/') + '"',
]

FeatherStaticLibPath = FeatherBuild + '/libfeather.a'
FeatherCodegenStaticLibPath = FeatherBuild + '/feather_codegen.a'
FeatherCompilerStaticLibPath = FeatherBuild + '/feather_compiler.a'
FeatherRuntimeLibPath = FeatherBuild + '/libfeather_runtime.a'
HasStaticFeather = Fs.is_file(FeatherStaticLibPath)
HasAotRuntime = Fs.is_file(FeatherRuntimeLibPath)

WinLibs = []
GuiLibs = []
if host_machine.system() == 'windows'
  WinLibs += Cpp.find_library('ws2_32', required : true)
  GuiLibs += [
    Cpp.find_library('shell32', required : true),
    Cpp.find_library('user32', required : true),
    Cpp.find_library('gdi32', required : true),
  ]
endif

ZstdDep = dependency(
  'libzstd',
  static : true,
  default_options : [
    'default_library=static',
    'b_lto=false',
    'bin_programs=false',
    'bin_tests=false',
    'bin_contrib=false',
  ],
  allow_fallback : true,
)

if HasStaticFeather
  FeatherStaticLibs = [FeatherStaticLibPath]
  if Fs.is_file(FeatherCodegenStaticLibPath)
    FeatherStaticLibs += [FeatherCodegenStaticLibPath]
  endif
  PackHostStaticLibs = FeatherStaticLibs
  if Fs.is_file(FeatherCompilerStaticLibPath)
    PackHostStaticLibs += [FeatherCompilerStaticLibPath]
  endif
  FeatherDep = declare_dependency(
    compile_args : FeatherIncArgs + ['-DFEATHER_STATIC'],
    link_args : FeatherStaticLibs,
    dependencies : WinLibs + [ZstdDep],
  )
  FeatherLinkDepends = FeatherStaticLibs
  PackHostDep = declare_dependency(
    compile_args : FeatherIncArgs + ['-DFEATHER_STATIC'],
    link_args : PackHostStaticLibs,
    dependencies : WinLibs + [ZstdDep],
  )
  PackHostLinkDepends = PackHostStaticLibs
else
  FeatherSharedImport = FeatherBuild + '/libfeather.lib'
  FeatherCodegenImport = FeatherBuild + '/feather_codegen.lib'
  FeatherCompilerImport = FeatherBuild + '/feather_compiler.lib'
  FeatherSharedLibs = [FeatherSharedImport]
  if Fs.is_file(FeatherCodegenImport)
    FeatherSharedLibs += [FeatherCodegenImport]
  endif
  PackHostSharedLibs = FeatherSharedLibs + [FeatherCompilerImport]
  FeatherDep = declare_dependency(
    compile_args : FeatherIncArgs,
    link_args : FeatherSharedLibs,
    dependencies : WinLibs + [ZstdDep],
  )
  FeatherLinkDepends = FeatherSharedLibs
  PackHostDep = declare_dependency(
    compile_args : FeatherIncArgs,
    link_args : PackHostSharedLibs,
    dependencies : WinLibs + [ZstdDep],
  )
  PackHostLinkDepends = PackHostSharedLibs
endif

CommonSources = files(
  'native/BundleFormat.cpp',
  'native/FeatherPackRuntimeModule.cpp',
  'native/NativeLoader.cpp',
)

# 1. Runtime Stub (Console subsystem, bytecode + JIT)
StubConsole = executable(
  'featherpack-stub',
  files('native/StubMain.cpp') + CommonSources,
  dependencies : [FeatherDep],
  link_depends : FeatherLinkDepends,
  win_subsystem : 'console',
)

# 2. Runtime Stub (Windows GUI subsystem - no console window, bytecode + JIT)
StubGui = executable(
  'featherpack-stub-gui',
  files('native/StubMain.cpp') + CommonSources,
  cpp_args : ['-DFEATHERPACK_GUI=1'],
  dependencies : [FeatherDep] + GuiLibs,
  link_depends : FeatherLinkDepends,
  win_subsystem : 'windows',
)

# 3. Interpreter-free AOT Stubs (Stage A: prebuilt exe + .fnc) and Static AOT Stub Libraries (Stage B: linked with bundle.obj)
if HasAotRuntime
  AotRuntimeCompileArgs = FeatherIncArgs + [
    '-DFEATHER_STATIC',
    '-DFEATHER_ENABLE_INTERPRETER=0',
    '-DFEATHER_ENABLE_COMPILER=0',
    '-DFEATHER_ENABLE_JIT=0',
    '-DFEATHER_ENABLE_DEBUGGER=0',
    '-DFEATHER_ENABLE_AOT=1',
    '-DFEATHERPACK_AOT_ONLY=1',
  ]
  FeatherAotRuntimeDep = declare_dependency(
    compile_args : AotRuntimeCompileArgs,
    link_args : [FeatherRuntimeLibPath],
    dependencies : WinLibs + [ZstdDep],
  )
  StubAotConsole = executable(
    'featherpack-stub-aot',
    files('native/StubMain.cpp') + CommonSources,
    override_options : ['b_lto=false'],
    dependencies : [FeatherAotRuntimeDep],
    link_depends : [FeatherRuntimeLibPath],
    win_subsystem : 'console',
  )
  StubAotGui = executable(
    'featherpack-stub-aot-gui',
    files('native/StubMain.cpp') + CommonSources,
    override_options : ['b_lto=false'],
    cpp_args : ['-DFEATHERPACK_GUI=1'],
    dependencies : [FeatherAotRuntimeDep] + GuiLibs,
    link_depends : [FeatherRuntimeLibPath],
    win_subsystem : 'windows',
  )
  StubStaticConsole = static_library(
    'libfeatherpack_stub_static',
    files('native/StubMain.cpp') + CommonSources,
    name_prefix : '',
    override_options : ['b_lto=false'],
    cpp_args : AotRuntimeCompileArgs + ['-DFEATHERPACK_STATIC_AOT=1'],
    dependencies : [ZstdDep],
  )
  StubStaticGui = static_library(
    'libfeatherpack_stub_static_gui',
    files('native/StubMain.cpp') + CommonSources,
    name_prefix : '',
    override_options : ['b_lto=false'],
    cpp_args : AotRuntimeCompileArgs + ['-DFEATHERPACK_STATIC_AOT=1', '-DFEATHERPACK_GUI=1'],
    dependencies : [ZstdDep],
  )
endif

# 4. Native module for FeatherPack scripts: packhost.felib.dll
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
  dependencies : [PackHostDep],
  link_depends : PackHostLinkDepends,
)
