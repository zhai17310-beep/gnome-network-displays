# Unit tests for the pure/deterministic modules. GTK/display-free, so they run
# in CI. Run with `meson test -C <builddir>`.

glib_dep = dependency('glib-2.0')
gio_dep = dependency('gio-2.0')
nettle_dep = dependency('nettle', version: '>= 3.6')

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

# Cast mirroring OFFER/ANSWER negotiation links the cc static library + deps.
test_cc_webrtc = executable(
  'test-cc-webrtc',
  'test-cc-webrtc.c',
  link_with: cc_cast_channel,
  dependencies: [cc_deps, glib_dep, gio_dep],
  include_directories: include_directories('../src/cc'),
)
test('cc-webrtc', test_cc_webrtc)

# Cast mirroring media primitives (AES-128-CTR frame crypto + RTP packetizer):
# pure and self-contained, so compile just the two needed .c files (+ nettle for
# AES-CTR) directly rather than linking the whole cc static lib.
test_cc_cast = executable(
  'test-cc-cast',
  'test-cc-cast.c', '../src/cc/cc-cast-crypto.c', '../src/cc/cc-cast-rtp.c',
  dependencies: [glib_dep, nettle_dep],
  include_directories: include_directories('../src/cc'),
)
test('cc-cast', test_cc_cast)

# Cast mirroring RTCP (Sender Report builder + receiver feedback parser +
# NTP/frame-id helpers): pure glib, compiled directly like the module above.
test_cc_cast_rtcp = executable(
  'test-cc-cast-rtcp',
  'test-cc-cast-rtcp.c', '../src/cc/cc-cast-rtcp.c',
  dependencies: [glib_dep],
  include_directories: include_directories('../src/cc'),
)
test('cc-cast-rtcp', test_cc_cast_rtcp)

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

test_nd_resolution = executable(
  'test-nd-resolution',
  'test-nd-resolution.c', '../src/nd-resolution.c',
  dependencies: [glib_dep],
  include_directories: include_directories('../src'),
)
test('nd-resolution', test_nd_resolution)

# Real appsrc/appsink and an owned clock, without PipeWire initialization.
gst_check_dep = dependency('gstreamer-check-1.0', required: false)
if gst_check_dep.found()
  test_pw_audio_timeline = executable(
    'test-pw-audio-timeline', 'test-pw-audio-timeline.c',
    dependencies: [gio_dep, dependency('gstreamer-app-1.0'), gst_check_dep,
                   dependency('libpipewire-0.3'),
                   meson.get_compiler('c').find_library('m', required: false)],
    include_directories: include_directories('../src'),
  )
  test('pw-audio-timeline', test_pw_audio_timeline, timeout: 30)
endif
