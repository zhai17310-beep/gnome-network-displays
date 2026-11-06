
subdir('wfd')
subdir('cc')
subdir('ap')

gnome_nd_common_sources = [
  'nd-firewalld.c',
  'nd-sink.c',
  'nd-client-event.c',
  'nd-provider.c',
  'nd-provider-deferred-removal.c',
  'nd-media-encoders.c',
  'nd-resolution.c',
  'nd-ui-helpers.c',
  'nd-meta-sink.c',
  'nd-meta-provider.c',
  'nd-display-store.c',
  'nd-wol.c',
  'nd-wfd-mice-sink.c',
  'nd-cc-sink.c',
  'nd-ap-sink.c',
  'nd-wfd-p2p-sink.c',
  'nd-wfd-p2p-provider.c',
  'nd-nm-device-registry.c',
  'nd-dummy-provider.c',
  'nd-dummy-wfd-sink.c',
  'nd-dummy-cc-sink.c',
  'nd-pw-sink.c',
  'nd-uri-helpers.c',
]

systemd_sources = [
  'nd-sd-wfd-mice-provider.c',
  'nd-sd-cc-provider.c',
]

avahi_sources = [
  'nd-wfd-mice-provider.c',
  'nd-cc-provider.c',
  'nd-ap-provider.c',
]

if get_option('systemd_resolved')
  gnome_nd_common_sources += systemd_sources
else
  gnome_nd_common_sources += avahi_sources
endif

enum_headers = files('nd-sink.h')

enum_sources = gnome.mkenums_simple(
  'nd-enum-types',
  sources: enum_headers,
)
gnome_nd_common_sources += enum_sources

gnome_nd_common_deps = [
  # cbrt() for the PipeWire volume curve in nd-pw-sink.c
  meson.get_compiler('c').find_library('m', required: false),
  dependency('gio-2.0', version: '>= 2.50'),
  dependency('gstreamer-1.0', version: '>= 1.18'),
  dependency('gstreamer-app-1.0', version: '>= 1.18'),
  dependency('gstreamer-pbutils-1.0', version: '>= 1.18'),
  dependency('gstreamer-plugins-base-1.0'),
  dependency('gstreamer-rtsp-server-1.0'),
  dependency('gtk4', version: '>= 4.13.0'),
  dependency('libnm', version: '>= 1.15'),
  dependency('libpipewire-0.3', version: '>= 0.3.40'),
  dependency('libportal-gtk4', version: '>= 0.7'),
  dependency('libadwaita-1', version: '>= 1.6.0'),
  dependency('libsecret-1'),
]

if get_option('systemd_resolved')
  gnome_nd_common_deps += [
    dependency('libsystemd', version: '>=259')
  ]
else
  gnome_nd_common_deps += [
    dependency('avahi-client'),
    dependency('avahi-gobject'),
  ]
endif

gnome_nd_common_deps += wfd_server_deps
gnome_nd_common_deps += cc_deps
gnome_nd_common_deps += ap_deps

gnome_nd_dbus_manager_sources = gnome.gdbus_codegen(
  'nd-dbus-manager',
  'org.gnome.NetworkDisplays.Manager.xml',
  interface_prefix: 'org.gnome.NetworkDisplays.',
  namespace: 'NdDBus'
)

gnome_nd_dbus_stream_sources = gnome.gdbus_codegen(
  'nd-dbus-stream',
  meson.current_source_dir() / 'org.gnome.NetworkDisplays.Stream.xml',
  interface_prefix: 'org.gnome.NetworkDisplays.',
  namespace: 'NdDBus'
)

gnome_nd_dbus_stream_manager_sources = gnome.gdbus_codegen(
  'nd-dbus-stream-manager',
  meson.current_source_dir() / 'org.gnome.NetworkDisplays.StreamManager.xml',
  interface_prefix: 'org.gnome.NetworkDisplays.',
  namespace: 'NdDBus'
)

# Daemon sources and dependencies
gnome_nd_daemon_sources = [
  'daemon/main.c',
  'daemon/nd-config.c',
  'daemon/nd-daemon.c',
  'daemon/nd-live-provider.c',
  'daemon/nd-live-sink.c',
  'daemon/nd-manager.c',
  'daemon/nd-systemd-helpers.c',
]

gnome_nd_daemon_sources += gnome_nd_common_sources

gnome_nd_daemon_sources += gnome_nd_dbus_manager_sources
gnome_nd_daemon_sources += gnome_nd_dbus_stream_sources
gnome_nd_daemon_sources += gnome_nd_dbus_stream_manager_sources

gnome_nd_dbus_systemd_sources = gnome.gdbus_codegen(
  'nd-dbus-systemd',
  meson.current_source_dir() / 'org.freedesktop.systemd1.Manager.xml',
  interface_prefix: 'org.freedesktop.systemd1.Manager.',
  namespace: 'NdDBus'
)

gnome_nd_daemon_sources += gnome_nd_dbus_systemd_sources

gnome_nd_daemon_deps = []
gnome_nd_daemon_deps += gnome_nd_common_deps

# Stream sources and dependencies
gnome_nd_stream_sources = [
  'stream/main.c',
  'stream/nd-stream.c',
]

gnome_nd_stream_sources += gnome_nd_common_sources
gnome_nd_stream_sources += gnome_nd_dbus_stream_sources

gnome_nd_stream_deps = []
gnome_nd_stream_deps += gnome_nd_common_deps

# Client sources and dependencies
gnome_nd_client_sources = [
  'client/main.c',
  'client/nd-client.c',
  'nd-ui-helpers.c',
  'nd-display-store.c',
  'nd-wol.c',
]
gnome_nd_client_sources += gnome_nd_dbus_manager_sources

gnome_nd_client_resources = gnome.compile_resources(
  'nd-client-resources',
  'client/network-displays-client.gresource.xml',
  c_name: 'nd_client',
  extra_args: ['--sourcedir', meson.current_source_dir() / 'client'],
  install: false
)
gnome_nd_client_sources += gnome_nd_client_resources

gnome_nd_client_deps = []
gnome_nd_client_deps += gnome_nd_common_deps

# App sources and dependencies
gnome_nd_app_sources = [
  'app/main.c',
  'app/nd-window.c',
  'daemon/nd-config.c',
]

gnome_nd_app_resources = gnome.compile_resources(
  'gnome-nd-app-resources',
  'app/gnome-network-displays.gresource.xml',
  extra_args: ['--sourcedir', meson.current_source_dir() / 'app'],
  c_name: 'gnome_screencast'
)

gnome_nd_app_sources += gnome_nd_app_resources
gnome_nd_app_sources += gnome_nd_common_sources

gnome_nd_app_deps = []
gnome_nd_app_deps += gnome_nd_common_deps

if build_daemon
  executable('network-displays-daemon',
    gnome_nd_daemon_sources,
    dependencies: gnome_nd_daemon_deps,
    install: true,
    link_with: [wfd_server, cc_cast_channel, ap_lib],
  )
  executable('network-displays-stream',
    gnome_nd_stream_sources,
    dependencies: gnome_nd_stream_deps,
    install: true,
    link_with: [wfd_server, cc_cast_channel, ap_lib],
    install_dir: get_option('libexecdir')
  )
  executable('network-displays-client',
    gnome_nd_client_sources,
    dependencies: gnome_nd_client_deps,
    install: true
  )

  # The client window against a fake Manager on a private bus. It #includes the
  # unit it tests, and skips without a display.
  client_lifetime_test = executable('test-client-lifetime',
    '../tests/test-client-lifetime.c', 'nd-ui-helpers.c', 'nd-display-store.c', 'nd-wol.c',
    gnome_nd_dbus_manager_sources, gnome_nd_client_resources,
    include_directories: include_directories('.', 'client'),
    dependencies: gnome_nd_client_deps,
    build_by_default: false,
  )
  test('client-lifetime', client_lifetime_test, timeout: 60)
endif

if build_app
  executable('gnome-network-displays',
    gnome_nd_app_sources,
    dependencies: gnome_nd_app_deps,
    install: true,
    link_with: [wfd_server, cc_cast_channel, ap_lib],
  )
endif

# Unit tests
client_event_test = executable('test-client-event',
  '../tests/test-client-event.c', 'nd-client-event.c',
  include_directories: include_directories('.'),
  dependencies: dependency('gio-2.0'),
  build_by_default: false,
)
test('client-event', client_event_test)

mice_client_event_test = executable('test-mice-client-event',
  '../tests/test-mice-client-event.c', 'nd-sink.c', 'nd-client-event.c',
  'nd-media-encoders.c', 'nd-resolution.c',
  enum_sources,
  include_directories: include_directories('.'),
  dependencies: gnome_nd_common_deps,
  link_with: wfd_server,
  build_by_default: false,
)
test('mice-client-event', mice_client_event_test)

p2p_client_event_test = executable('test-p2p-client-event',
  '../tests/test-p2p-client-event.c', 'nd-sink.c', 'nd-client-event.c', 'nd-firewalld.c',
  'nd-media-encoders.c', 'nd-resolution.c',
  enum_sources,
  include_directories: include_directories('.'),
  dependencies: gnome_nd_common_deps,
  link_with: wfd_server,
  build_by_default: false,
)
test('p2p-client-event', p2p_client_event_test)

# Forced sinks go with the last discovered sink of their display.
meta_provider_test = executable('test-meta-provider',
  '../tests/test-meta-provider.c', 'nd-meta-provider.c', 'nd-meta-sink.c',
  'nd-provider.c', 'nd-sink.c',
  enum_sources,
  include_directories: include_directories('.'),
  dependencies: gnome_nd_common_deps,
  build_by_default: false,
)
test('meta-provider', meta_provider_test)

cc_sink_owner_test = executable('test-cc-sink-owner',
  '../tests/test-cc-sink-owner.c', 'nd-sink.c', 'nd-media-encoders.c', 'nd-resolution.c',
  enum_sources,
  include_directories: include_directories('.'),
  dependencies: gnome_nd_common_deps,
  link_with: cc_cast_channel,
  build_by_default: false,
)
test('cc-sink-owner', cc_sink_owner_test)

if build_daemon
  # The daemon's Manager and live provider against a fake systemd on a private bus.
  discovery_manager_test = executable(
    'test-discovery-manager', '../tests/test-discovery-manager.c',
    'daemon/nd-config.c', 'daemon/nd-live-provider.c', 'daemon/nd-live-sink.c',
    'daemon/nd-systemd-helpers.c', gnome_nd_common_sources,
    gnome_nd_dbus_manager_sources, gnome_nd_dbus_stream_sources,
    gnome_nd_dbus_stream_manager_sources, gnome_nd_dbus_systemd_sources,
    dependencies: gnome_nd_common_deps,
    link_with: [wfd_server, cc_cast_channel, ap_lib],
    include_directories: include_directories('.'),
    build_by_default: false,
  )
  test('discovery-manager', discovery_manager_test, timeout: 120)
endif

if build_app
  # The app window with synthetic sinks; skips without a display.
  discovery_window_test = executable(
    'test-discovery-window', '../tests/test-discovery-window.c', 'daemon/nd-config.c',
    gnome_nd_common_sources, gnome_nd_app_resources,
    dependencies: gnome_nd_common_deps,
    link_with: [wfd_server, cc_cast_channel, ap_lib],
    include_directories: include_directories('.'),
    build_by_default: false,
  )
  test('discovery-window', discovery_window_test, timeout: 60)
endif
