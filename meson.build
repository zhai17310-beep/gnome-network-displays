project('gnome-network-displays', 'c',
  version: '1.0.0-alpha.1',
  meson_version: '>= 0.59.0',
)

gnome = import('gnome')
i18n = import('i18n')

prefix = get_option('prefix')
datadir = get_option('datadir')
sysconfdir = get_option('sysconfdir')
localedir = get_option('localedir')
icondir = join_paths(datadir, 'icons')

# Resolve directory paths - join_paths handles absolute paths correctly
# (if second arg is absolute, it replaces the first)
full_datadir = join_paths(prefix, datadir)
full_localedir = join_paths(prefix, localedir)

# sysconfdir is special: for system installs (/usr) it should be /etc, not /usr/etc
# When prefix is /usr and sysconfdir is relative 'etc', we want /etc
# When prefix is /usr/local, we want /usr/local/etc (the default)
if prefix == '/usr' and not sysconfdir.startswith('/')
  full_sysconfdir = '/' + sysconfdir
else
  full_sysconfdir = join_paths(prefix, sysconfdir)
endif

config_h = configuration_data()
config_h.set_quoted('PACKAGE_VERSION', meson.project_version())
config_h.set_quoted('GETTEXT_PACKAGE', 'gnome-network-displays')
config_h.set_quoted('LOCALEDIR', full_localedir)
config_h.set_quoted('DATADIR', full_datadir)
config_h.set_quoted('SYSCONFDIR', full_sysconfdir)
config_h.set_quoted('STREAM_BINARY_PATH', join_paths(prefix, get_option('libexecdir'), 'network-displays-stream'))

if get_option('systemd_resolved')
  config_h.set('HAVE_SYSTEMD_RESOLVED', 1)
else
  config_h.set('HAVE_AVAHI', 1)
endif

configure_file(
  output: 'gnome-network-displays-config.h',
  configuration: config_h,
)
add_project_arguments([
  '-I' + meson.current_build_dir(),
  '-DG_LOG_DOMAIN="Gnd"',
], language: 'c')

enable_firewalld_zone = get_option('firewalld_zone')
build_daemon = get_option('build_daemon')
build_app = get_option('build_app')
build_extension = get_option('build_extension')

subdir('data')
subdir('src')
subdir('tests')
subdir('po')

if build_extension
  subdir('network-displays@gnome.org')
endif

gnome.post_install(
  gtk_update_icon_cache: true,
  update_desktop_database: true,
)
