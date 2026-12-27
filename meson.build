project('ardonium-player', 'c',
  version: '0.1.0',
  license: 'GPL-3.0-or-later',
  meson_version: '>= 1.3.0',
  default_options: ['c_std=gnu11', 'warning_level=2', 'buildtype=debugoptimized'],
)

add_project_arguments('-D_GNU_SOURCE', '-Wshadow', '-Wno-missing-field-initializers', language: 'c')

fs = import('fs')
m = meson.get_compiler('c').find_library('m')
threads = dependency('threads')
ffmpeg = [
  dependency('libavformat'),
  dependency('libavcodec'),
  dependency('libavutil'),
  dependency('libswresample'),
]

src = include_directories('src')

# how it sounds
engine = static_library('ardonium-engine',
  'src/engine/decoder.c',
  'src/engine/deck.c',
  'src/engine/engine.c',
  'src/engine/limiter.c',
  'src/engine/output-pipewire.c',
  'src/engine/reverb.c',
  include_directories: src,
  dependencies: [ffmpeg, dependency('rubberband'), dependency('libpipewire-0.3'), threads, m],
)
engine_dep = declare_dependency(
  link_with: engine,
  include_directories: src,
  dependencies: [threads, m],
)

# what plays
library = static_library('ardonium-library', 'src/library/music_queue.c')
library_dep = declare_dependency(link_with: library, include_directories: src)

# built as soon as the file is there
if fs.exists('tools/ardonium-player.c')
  executable('ardonium-player', 'tools/ardonium-player.c',
    dependencies: [engine_dep, library_dep], install: true)
endif

test('queue', executable('queue-test', 'tests/queue-test.c', dependencies: library_dep))
test('engine', executable('engine-test', 'tests/engine-test.c', dependencies: engine_dep),
  timeout: 180)
test('formats', executable('format-test', 'tests/format-test.c', dependencies: engine_dep),
  timeout: 180)
