subdir('icons')

if build_daemon
  # Systemd user service
  service_conf = configuration_data()
  service_conf.set('bindir', get_option('prefix') / get_option('bindir'))

  configure_file(
    input: 'network-displays-daemon.service.in',
    output: 'network-displays-daemon.service',
    configuration: service_conf,
    install: true,
    install_dir: get_option('prefix') / 'lib' / 'systemd' / 'user'
  )

  client_desktop_file = i18n.merge_file(
    input: 'org.gnome.NetworkDisplays.Client.desktop.in',
    output: 'org.gnome.NetworkDisplays.Client.desktop',
    type: 'desktop',
    po_dir: '../po',
    install: true,
    install_dir: join_paths(get_option('datadir'), 'applications')
  )

  client_desktop_utils = find_program('desktop-file-validate', required: false)
  if client_desktop_utils.found()
    test('Validate Client desktop file', client_desktop_utils,
      args: [client_desktop_file]
    )
  endif

  client_appstream_file = i18n.merge_file(
    input: 'org.gnome.NetworkDisplays.Client.metainfo.xml.in',
    output: 'org.gnome.NetworkDisplays.Client.metainfo.xml',
    po_dir: '../po',
    install: true,
    install_dir: join_paths(get_option('datadir'), 'metainfo')
  )

  appstreamcli = find_program('appstreamcli', required: false)
  if appstreamcli.found()
    test(
      'validate-metainfo', appstreamcli,
      args: [
        'validate', '--no-net', '--explain', client_appstream_file.full_path()
      ]
    )
  endif
endif

if build_app
  app_desktop_file = i18n.merge_file(
    input: 'org.gnome.NetworkDisplays.desktop.in',
    output: 'org.gnome.NetworkDisplays.desktop',
    type: 'desktop',
    po_dir: '../po',
    install: true,
    install_dir: join_paths(get_option('datadir'), 'applications')
  )

  app_desktop_utils = find_program('desktop-file-validate', required: false)
  if app_desktop_utils.found()
    test('Validate App desktop file', app_desktop_utils,
      args: [app_desktop_file]
    )
  endif

  app_appstream_file = i18n.merge_file(
    input: 'org.gnome.NetworkDisplays.metainfo.xml.in',
    output: 'org.gnome.NetworkDisplays.metainfo.xml',
    po_dir: '../po',
    install: true,
    install_dir: join_paths(get_option('datadir'), 'metainfo')
  )

  appstreamcli = find_program('appstreamcli', required: false)
  if appstreamcli.found()
    test(
      'validate-metainfo', appstreamcli,
      args: [
        'validate', '--no-net', '--explain', app_appstream_file.full_path()
      ]
    )
  endif
endif

if enable_firewalld_zone
  install_data(
    'P2P-WiFi-Display.xml',
    install_dir: join_paths(get_option('prefix'), 'lib', 'firewalld', 'zones')
  )
endif
