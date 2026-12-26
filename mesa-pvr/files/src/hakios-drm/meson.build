libhakios_drm = static_library(
  'hakios_drm',
  ['hakios_drm_pvr.c'],
  include_directories : [include_directories('.'), inc_include],
  c_args : ['-Wno-unused-parameter'],
  gnu_symbol_visibility : 'default',
)

dep_hakios_drm = declare_dependency(
  link_with : libhakios_drm,
  include_directories : include_directories('.'),
  link_args : ['-framework', 'IOKit', '-framework', 'CoreFoundation'],
)
