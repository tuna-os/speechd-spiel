project('speechd-spiel', 'c',
  version: '0.1.0',
  license: 'GPL-2.0-or-later AND BSD-2-Clause',
  meson_version: '>= 0.60',
  default_options: ['warning_level=2', 'c_std=gnu11'])

cc = meson.get_compiler('c')
add_project_arguments(
  cc.get_supported_arguments(['-Wno-unused-parameter', '-Wno-missing-field-initializers']),
  language: 'c')

glib = dependency('glib-2.0', version: '>= 2.76')
gio = dependency('gio-2.0', version: '>= 2.76')
gst = dependency('gstreamer-1.0')
gstapp = dependency('gstreamer-app-1.0')
spiel = dependency('spiel-1.0', version: '>= 1.0.4')
# only for the installed headers speechd_types.h and spd_audio_plugin.h
speechd = dependency('speech-dispatcher', version: '>= 0.11')
threads = dependency('threads')

modulebindir = get_option('modulebindir')
if modulebindir == ''
  modulebindir = speechd.get_variable(pkgconfig: 'modulebindir',
    pkgconfig_define: ['prefix', get_option('prefix')],
    default_value: get_option('prefix') / get_option('libexecdir') / 'speech-dispatcher-modules')
endif
moduleconfdir = get_option('moduleconfdir')
if moduleconfdir == ''
  moduleconfdir = get_option('sysconfdir') / 'speech-dispatcher' / 'modules'
endif

vendor_inc = include_directories('src/vendor/speechd')

# speech-dispatcher's BSD-licensed module helper (libspeechd_module), which
# distributions do not ship; see src/vendor/speechd/SOURCE
speechd_module = static_library('speechd_module',
  'src/vendor/speechd/module_main.c',
  'src/vendor/speechd/module_process.c',
  'src/vendor/speechd/module_readline.c',
  include_directories: vendor_inc,
  dependencies: [speechd, threads],
  c_args: cc.get_supported_arguments(['-Wno-sign-compare', '-Wno-unused-result']))

segment = static_library('segment', 'src/segment.c', dependencies: glib)

sd_spiel = executable('sd_spiel', 'src/spiel.c',
  include_directories: vendor_inc,
  link_with: [speechd_module, segment],
  dependencies: [glib, gio, gst, gstapp, spiel, speechd, threads],
  install: true,
  install_dir: modulebindir)

install_data('data/spiel.conf', install_dir: moduleconfdir)

if get_option('tests')
  subdir('tests')
endif

summary({
  'module binary': modulebindir / 'sd_spiel',
  'module config': moduleconfdir / 'spiel.conf',
})
