# Unit tests for the pure/deterministic modules. GTK/display-free, so they run
# in CI. Run with `meson test -C <builddir>`.

glib_dep = dependency('glib-2.0')
gio_dep = dependency('gio-2.0')

# AirPlay crypto + TLV link the airplay static library and its deps.
test_ap_crypto = executable(
  'test-ap-crypto',
  'test-ap-crypto.c',
  link_with: ap_lib,
  dependencies: ap_deps,
  include_directories: include_directories('../src/ap'),
)
test('ap-crypto', test_ap_crypto)

test_ap_tlv = executable(
  'test-ap-tlv',
  'test-ap-tlv.c',
  link_with: ap_lib,
  dependencies: ap_deps,
  include_directories: include_directories('../src/ap'),
)
test('ap-tlv', test_ap_tlv)

test_ap_plist = executable(
  'test-ap-plist',
  'test-ap-plist.c',
  link_with: ap_lib,
  dependencies: ap_deps,
  include_directories: include_directories('../src/ap'),
)
test('ap-plist', test_ap_plist)

test_ap_mirror_transport = executable(
  'test-ap-mirror-transport',
  'test-ap-mirror-transport.c',
  link_with: ap_lib,
  dependencies: ap_deps,
  include_directories: include_directories('../src/ap'),
)
test('ap-mirror-transport', test_ap_mirror_transport, timeout: 60)

test_ap_rtsp_client = executable(
  'test-ap-rtsp-client',
  'test-ap-rtsp-client.c',
  link_with: ap_lib,
  dependencies: ap_deps,
  include_directories: include_directories('../src/ap'),
)
test('ap-rtsp-client', test_ap_rtsp_client)

# Small self-contained modules compiled directly.
test_nd_wol = executable(
  'test-nd-wol',
  'test-nd-wol.c', '../src/nd-wol.c',
  dependencies: [glib_dep, gio_dep],
  include_directories: include_directories('../src'),
)
test('nd-wol', test_nd_wol)

test_nd_display_store = executable(
  'test-nd-display-store',
  'test-nd-display-store.c', '../src/nd-display-store.c',
  dependencies: [glib_dep, gio_dep],
  include_directories: include_directories('../src'),
)
test('nd-display-store', test_nd_display_store)
