gnome4themeselector_sources = [
  'main.c',
  'gnome4themeselector-application.c',
  'gnome4themeselector-window.c',
]

gnome4themeselector_deps = [
  dependency('gtk4'),
  dependency('libadwaita-1', version: '>= 1.4'),
]

gnome4themeselector_sources += gnome.compile_resources('gnome4themeselector-resources',
  'gnome4themeselector.gresource.xml',
  c_name: 'gnome4themeselector'
)

executable('gnome4themeselector', gnome4themeselector_sources,
  dependencies: gnome4themeselector_deps,
       install: true,
)
