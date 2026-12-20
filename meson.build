project('AppStream', 'c',
  meson_version: '>=1.0',
  default_options: ['c_std=gnu17', 'cpp_std=c++20'],

  license: 'LGPL-2.1-or-later',
  version: '1.2.5',
)

cc = meson.get_compiler('c')
source_root = meson.project_source_root()

as_version = meson.project_version()
as_api_level = '5'
asc_api_level = '1'

varr = as_version.split('.')
as_major_version = varr[0]
as_minor_version = varr[1]
as_micro_version = varr[2]
as_data_installdir = get_option('prefix') / get_option('datadir') / 'appstream'

#
# Configure files
#
conf = configuration_data()
conf.set('AS_MAJOR_VERSION_CONF', as_major_version)
conf.set('AS_MINOR_VERSION_CONF', as_minor_version)
conf.set('AS_MICRO_VERSION_CONF', as_micro_version)
conf.set_quoted('PACKAGE_VERSION', as_version)
conf.set_quoted('GETTEXT_PACKAGE', 'appstream')
conf.set_quoted('LOCALEDIR',
                get_option('prefix') / get_option('localedir'))
conf.set_quoted('LOCALSTATEDIR',
                get_option('prefix') / get_option('localstatedir'))
conf.set_quoted('LIBEXECDIR',
                get_option('prefix') / get_option('libexecdir'))
conf.set_quoted('LIBDIR',
                get_option('prefix') / get_option('libdir'))
conf.set_quoted('AS_DATADIR',
                as_data_installdir)
conf.set_quoted('BINDIR',
                get_option('prefix') / get_option('bindir'))
conf.set_quoted('SYSCONFDIR',
                get_option('prefix') / get_option('sysconfdir'))
conf.set('_DEFAULT_SOURCE', true)
conf.set('HAVE_APT_SUPPORT', get_option('apt-support'))
conf.set('HAVE_STEMMING', get_option('stemming'))
conf.set('HAVE_SYSTEMD', get_option('systemd'))
display_detection = get_option('display-detection')
wayland_enabled = false
macos_display_enabled = false
if display_detection == 'wayland'
    # explicitly requested, so build the Wayland backend on any platform
    wayland_enabled = true
elif display_detection == 'auto'
    # auto-select a backend per platform
    if host_machine.system() == 'darwin'
        macos_display_enabled = true
    elif host_machine.system() != 'windows'
        wayland_enabled = true
    endif
endif
conf.set('HAVE_DISPLAY_DETECTION', display_detection != 'none')
conf.set('HAVE_WAYLAND', wayland_enabled)
conf.set('HAVE_MACOS_DISPLAY', macos_display_enabled)
conf.set('HAVE_ZSTD', get_option('zstd-support'))
conf.set('HAVE_BLAKE3', get_option('blake3-support'))
conf.set('ASC_MEDIAWORKER_USE_LIBEXEC', get_option('mediaworker-dir') == 'libexecdir')

conf.set('HAVE_LINUX_OPENAT2_H', cc.has_header('linux/openat2.h'))
conf.set('HAVE_OPENAT2', cc.has_header_symbol('fcntl.h', 'openat2', args: '-D_GNU_SOURCE'))
conf.set('HAVE_DLADDR', cc.has_header_symbol('dlfcn.h', 'dladdr', args: '-D_GNU_SOURCE'))
conf.set('HAVE_MEMFD_CREATE', cc.has_header_symbol('sys/mman.h', 'memfd_create', args: '-D_GNU_SOURCE'))
conf.set('HAVE_MALLOC_TRIM', cc.has_header_symbol('malloc.h', 'malloc_trim'))
conf.set('HAVE_LANDLOCK', cc.has_header('linux/landlock.h') and cc.has_header_symbol('sys/syscall.h', 'SYS_landlock_create_ruleset'))

root_inc_dir = include_directories ('.')

#
# Custom C flags
#

if cc.get_id() == 'msvc'
  error('MSVC is not supported as it does not support modern C11 features and __attribute__((cleanup))')
endif

sanitizer_libs = []
if get_option('maintainer')
    maintainer_c_args = [
      '-Werror',
      '-Wall',
      '-Wextra',
      '-Wcast-align',
      '-Wno-uninitialized',
      '-Wempty-body',
      '-Winit-self',
      '-Wnull-dereference',
      '-Wfloat-equal',
      '-Wno-error=comment',
      '-Werror=format-security',
    ]
    add_project_arguments(maintainer_c_args, language: 'c')
    add_project_arguments(maintainer_c_args, language: 'cpp')
endif

if get_option('static-analysis') and host_machine.system() != 'windows'
  if cc.get_id() != 'gcc'
    error('You need to compile with GCC to run the static analyzer!')
  endif

  # enable static analyzer
  add_project_arguments(['-fanalyzer'], language : 'c')

  # make false-positive non-fatal with GCC 12 for now
  if cc.version().version_compare('>11<13')
    add_project_arguments(['-Wno-error=analyzer-use-of-uninitialized-value'], language : 'c')
  endif

  # g_error() ends in a deliberate `for (;;) ;` so GCC knows control does not
  # return from it. The analyzer flags that as an infinite loop, which it is -
  # nothing we can fix on our side, unfortunately.
  if cc.version().version_compare('>13')
    add_project_arguments(['-Wno-analyzer-infinite-loop'], language : 'c')
  endif
endif

# a few compiler warning flags we always want enabled
add_project_arguments(
  cc.get_supported_arguments([
    '-Werror=shadow',
    '-Werror=empty-body',
    '-Werror=strict-prototypes',
    '-Werror=missing-prototypes',
    '-Werror=implicit-function-declaration',
    '-Werror=pointer-arith',
    '-Werror=missing-declarations',
    '-Werror=return-type',
    '-Werror=int-conversion',
    '-Werror=incompatible-pointer-types',
    '-Werror=misleading-indentation',
    '-Werror=missing-include-dirs',
    '-Werror=declaration-after-statement',
    '-Werror=format-security',

    '-Wno-missing-field-initializers',
    '-Wno-error=missing-field-initializers',
    '-Wno-unused-parameter',
    '-Wno-error=unused-parameter',
  ]),
  language: 'c'
)
add_project_arguments(
  '-Wno-unused-parameter',
  '-Werror=empty-body',
  '-Werror=pointer-arith',
  '-Werror=init-self',
  '-Werror=missing-declarations',
  '-Werror=return-type',
  '-Werror=misleading-indentation',
  '-Werror=format-security',

  language: 'cpp'
)

# Vendor extensions in system headers

# On glibc, _POSIX_C_SOURCE *adds* symbols to the namespace. On the BSDs and
# Darwin it *removes* non-POSIX symbols instead, hiding things we need.
if host_machine.system() == 'linux'
    add_project_arguments('-D_POSIX_C_SOURCE=202405L', language: 'c')
endif

if cc.get_id() == 'clang'
    # Clang doesn't understand autofree helpers on GMutexLocker and thinks
    # these variables are irrelevant, so this warning when used with Clang
    # gives many false-positives
    add_project_arguments(
      '-Wno-unused-variable',
      language: 'c'
    )
endif

add_project_arguments('-DAS_COMPILATION', language: 'c')

#
# Dependencies
#
glib_dep = dependency('glib-2.0', version: '>= 2.62')
gobject_dep = dependency('gobject-2.0', version: '>= 2.62')
gio_dep = dependency('gio-2.0', version: '>= 2.62')
gmodule_dep = dependency('gmodule-2.0', version: '>= 2.62')
gio_unix_dep = dependency('gio-unix-2.0', version: '>= 2.62')
curl_dep = dependency('libcurl', version: '>= 7.62')
xml2_dep = dependency('libxml-2.0', version: '>= 2.9')
fyaml_dep = dependency('libfyaml', version: '>= 0.8')
xmlb_dep = dependency('xmlb', version: '>= 0.3.14',
                      fallback: ['libxmlb', 'libxmlb_dep'],
                      default_options: ['gtkdoc=false', 'introspection=false'])
m_dep = cc.find_library('m', required: false)

if get_option('zstd-support')
    zstd_dep = dependency('libzstd', required: get_option('zstd-support'))
else
    zstd_dep = dependency('', required: false)
endif
if get_option('systemd')
    libsystemd_dep = dependency('libsystemd', 'libelogind', required: get_option('systemd'))
else
    libsystemd_dep = dependency('', required: false)
endif
if wayland_enabled
    # we only need the wayland-client headers at build time, the actual
    # library is loaded dynamically at runtime if it is available
    wayland_client_dep = dependency('wayland-client', version: '>= 1.15')
    wayland_client_dep = wayland_client_dep.partial_dependency(compile_args: true, includes: true)
else
    wayland_client_dep = dependency('', required: false)
endif
if macos_display_enabled
    coregraphics_dep = dependency('appleframeworks', modules: ['CoreGraphics'])
else
    coregraphics_dep = dependency('', required: false)
endif

if get_option ('gir')
    # ensure we have a version of GIR that isn't broken with Meson
    # (prior versions failed when any non-GObject library was linked)
    dependency('gobject-introspection-1.0', version: '>=1.56')
endif

stemmer_dep = dependency('', required: false)
if get_option('stemming')
    # Snowball doesn't have an upstream pkg-conf file, but some distros conveniently add one
    # See https://github.com/snowballstem/snowball/issues/190
    stemmer_dep = dependency('libstemmer', required: false)
    if not stemmer_dep.found()
        stemmer_dep = cc.find_library('stemmer', required: true)
    endif

    # The Snowball header is either installed directly into an include directory,
    # or into a "libstemmer" subdirectory of it.
    if cc.has_header('libstemmer.h', dependencies: [stemmer_dep])
        conf.set('HAVE_LIBSTEMMER_SUBDIR', false)
    elif cc.has_header('libstemmer/libstemmer.h', dependencies: [stemmer_dep])
        conf.set('HAVE_LIBSTEMMER_SUBDIR', true)
    else
        error('Unable to find Snowball header "libstemmer.h". Please ensure libstemmer/Snowball is installed properly in order to continue.')
    endif
endif

# use gperf for faster string -> enum matching
gperf = find_program('gperf')

# Add libfyaml version macros for version checking in C code
fyaml_ver_parts = fyaml_dep.version().split('.')
fyaml_major = fyaml_ver_parts[0].to_int()
fyaml_minor = fyaml_ver_parts[1].to_int()
fyaml_micro = fyaml_ver_parts.length() > 2 ? fyaml_ver_parts[2].to_int() : 0
conf.set('_FYAML_MAJOR_VERSION', fyaml_major)
conf.set('_FYAML_MINOR_VERSION', fyaml_minor)
conf.set('_FYAML_MICRO_VERSION', fyaml_micro)

# configure config.h file (finally)
configure_file(output: 'config.h', configuration: conf)

#
# Modules
#
fs   = import('fs')
glib = import('gnome')
i18n = import('i18n')
pkgc = import('pkgconfig')

#
# Directories
#
subdir('src/')
subdir('compose/')
subdir('tools/')
subdir('po/')
subdir('data/')
subdir('contrib/')
subdir('docs/')
subdir('tests/')
subdir('qt/')
