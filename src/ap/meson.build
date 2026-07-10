
ap_sources = [
  'ap-media-factory.c',
  'ap-tlv.c',
  'ap-srp.c',
  'ap-crypto.c',
  'ap-plist.c',
  'ap-cipher.c',
  'ap-rtsp-client.c',
  'ap-pairing.c',
  'ap-mirror-transport.c',
  'ap-audio-transport.c',
  'ap-session.c',
]

cc = meson.get_compiler('c')

# Crypto stack (GNOME-idiomatic, avoids OpenSSL):
#  - nettle:  ed25519, x25519 (curve25519), chacha20-poly1305, sha512, hmac, hkdf
#  - hogweed: nettle's public-key half (ed25519/curve25519), needs GMP
#  - gmp:     SRP-6a big-integer modular arithmetic (no pkg-config file, found by lib)
#  - libplist: AirPlay binary property lists
ap_deps = [
  dependency('glib-2.0'),
  dependency('gio-2.0'),
  dependency('gstreamer-1.0', version: '>= 1.14'),
  dependency('gstreamer-app-1.0', version: '>= 1.14'),
  dependency('nettle', version: '>= 3.6'),
  dependency('hogweed', version: '>= 3.6'),
  cc.find_library('gmp', required: true),
  dependency('libplist-2.0'),
  # the upstream force-key-unit event (ap-media-factory.c)
  dependency('gstreamer-video-1.0'),
]

ap_lib = static_library(
  'ap',
  ap_sources,
  dependencies: ap_deps,
)
