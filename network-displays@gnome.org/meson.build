# GNOME Shell Extension installation

extension_uuid = 'network-displays@gnome.org'

# Install to the system-wide extensions directory
extension_install_dir = get_option('datadir') / 'gnome-shell' / 'extensions' / extension_uuid

install_data(
  'extension.js',
  'metadata.json',
  install_dir: extension_install_dir
)

install_data(
  'lib/displayMenuItem.js',
  'lib/indicator.js',
  'lib/manager.js',
  'lib/util.js',
  install_dir: extension_install_dir / 'lib'
)
