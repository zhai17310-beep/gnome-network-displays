
cc_sources = [
  'cast_channel.pb-c.c',
  'cc-comm.c',
  'cc-ctrl.c',
  'cc-json-helper.c',
  'cc-http-server.c',
  'cc-media-factory.c',
  'cc-webrtc.c',
  'cc-webrtc-session.c',
  'cc-cast-crypto.c',
  'cc-cast-rtcp.c',
  'cc-cast-rtp.c',
  'cc-mirror-factory.c',
]

#enum_headers = files()
#
#gnome_nd_sources += gnome.mkenums_simple(
#  'nd-enum-types',
#  sources: enum_headers,
#)

cc_deps = [
  dependency('libprotobuf-c', version: '>= 1.0.0'),
  dependency('json-glib-1.0', version: '>= 1.0'),
  dependency('libsoup-3.0', version: '>= 3.0'),
  dependency('gstreamer-rtsp-server-1.0'),
  # Cast mirroring media sender (cc-mirror-factory.c) taps the encoded frames
  # with appsinks, like the AirPlay mirror factory. gstreamer-video provides
  # the upstream force-key-unit event used for RTCP PLI handling.
  dependency('gstreamer-1.0', version: '>= 1.18'),
  dependency('gstreamer-app-1.0', version: '>= 1.18'),
  dependency('gstreamer-video-1.0', version: '>= 1.18'),
  # AES-128-CTR frame crypto (cc-cast-crypto.c). nettle is already a linked dep
  # of the AirPlay static lib; reused here to avoid pulling in OpenSSL.
  dependency('nettle', version: '>= 3.6'),
]

cc_cast_channel = static_library(
  'cc-cast-channel',
  cc_sources,
  dependencies: cc_deps,
)

# The test #includes cc-comm.c, so it must link cc_cast_channel as a plain
# archive: link_whole would define the cc_comm_* symbols twice.
comm_cleanup_test = executable(
  'test-cc-comm-cleanup', '../../tests/test-cc-comm-cleanup.c', '../nd-media-encoders.c',
  dependencies: [cc_deps, meson.get_compiler('c').find_library('m', required: false)],
  link_with: cc_cast_channel,
  include_directories: include_directories('..'),
)
test('cc-comm-cleanup', comm_cleanup_test, timeout: 10)

# Exercise actual Soup listener and queued callback teardown on loopback.
# Like the test above, it #includes the unit it tests (cc-http-server.c).
http_lifetime_test = executable(
  'test-cc-http-lifetime', '../../tests/test-cc-http-lifetime.c', '../nd-media-encoders.c',
  dependencies: cc_deps,
  link_with: cc_cast_channel,
  include_directories: include_directories('..'),
)
test('cc-http-lifetime', http_lifetime_test, timeout: 30)
