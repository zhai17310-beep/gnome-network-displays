# GNOME Network Displays

GNOME Network Displays enables wireless screen mirroring to external displays. It supports:

- **Wi-Fi Display (Miracast P2P)** – P2P wireless display streaming over Wi-Fi Direct
- **MICE (Miracast over Infrastructure)** – Miracast streaming on the local network
- **Chromecast** – Streaming to Google Cast-enabled devices on the local network
- **AirPlay protocol** – Mirroring to AirPlay 2 receivers (Apple TV and compatible devices) on the local network

The application streams your selected monitor using the mutter screencast portal.

## Deployment Models

GNOME Network Displays offers two deployment models:

### Standalone Application

The classic `gnome-network-displays` application provides an all-in-one solution for discovering and streaming to network displays. It's also what's run when using the flatpak. Install it from Flathub: https://flathub.org/apps/org.gnome.NetworkDisplays.

### Daemon/Client/Stream Architecture

For tighter desktop integration, GNOME Network Displays can run as a set of cooperating components:

- **`network-displays-daemon`** – A background service that discovers displays on the network and manages streaming sessions. Exposes the D-Bus (`org.gnome.NetworkDisplays.Manager`) API. Runs as `network-displays-daemon.service` systemd user service.
- **`network-displays-client`** – The `org.gnome.NetworkDisplays.Client` app. A lightweight GTK4 UI that communicates with the daemon
- **`network-displays-stream`** – A helper process (in `libexec`) that handles the actual media streaming for a session. Instances are created by the daemon as systemd transient services.

This architecture enables the `network-displays@gnome.org` GNOME Shell Extension to add network display controls directly to the GNOME quick settings panel.

On Fedora:
```shell
# Install with GNOME Shell extension (recommended for GNOME users)
dnf install gnome-network-displays-extension

# On non-GNOME desktops, skip the extension
dnf install --setopt install_weak_deps=False gnome-network-displays

# Enable daemon user service
systemctl --user enable --now network-displays-daemon.service
```

## Requirements

- **GLib 2.74+**
- **GStreamer 1.18+** with RTSP server support (mpegtsmux with aggregator latency)
- **NetworkManager 1.15.2+** with `wpa_supplicant` (for P2P/Miracast)
- **GTK4 4.13+** and **libadwaita 1.6+**
- **PipeWire 0.3.40+** for desktop audio capture
- **Video encoder**: VA-API (vah264enc or vaapih264enc), openh264 or x264; vp8enc for Chromecast mirroring without H.264
- **Audio encoder**: fdkaacenc, faac or avenc_aac (AAC); opusenc for Chromecast mirroring
- **libsecret** for the stored AirPlay protocol pairing identity
- **Avahi** or **systemd 259+** for classic avahi or systemd-resolved (new in v259) based mDNS discovery
- **AirPlay 2 receiver** (e.g. Apple TV) for AirPlay protocol mirroring

## Development

Building from Source.

### Install Dependencies

**Fedora:**
```bash
dnf builddep gnome-network-displays
```

**Ubuntu/Debian:**
```bash
apt install gettext \
  libgstrtspserver-1.0-dev libgstreamer-plugins-base1.0-dev \
  libgtk-4-dev libnm-dev libpipewire-0.3-dev libprotobuf-c-dev libjson-glib-dev \
  libsoup-3.0-dev libportal-gtk4-dev libadwaita-1-dev libsystemd-dev \
  libsecret-1-dev libplist-dev nettle-dev libgmp-dev
```

(`libplist-dev`, `nettle-dev` and `libgmp-dev` provide the property-list and
crypto libraries the AirPlay protocol backend needs.)

For Avahi-based discovery instead of systemd-resolved:
```bash
apt install libavahi-client-dev libavahi-gobject-dev
```

### Build

```bash
git clone https://gitlab.gnome.org/GNOME/gnome-network-displays.git
cd gnome-network-displays
meson setup build
meson compile -C build
meson install -C build
```

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `build_app` | `true` | Build the standalone `gnome-network-displays` application |
| `build_daemon` | `true` | Build the daemon/client/stream components |
| `systemd_resolved` | `false` | Use systemd-resolved instead of avahi for mDNS discovery (requires libsystemd ≥259) |
| `firewalld_zone` | `true` | Install firewalld zone configuration |

Example with custom options:
```bash
meson setup build -Dbuild_app=false -Dsystemd_resolved=true
```

## Configuration

The daemon reads configuration from INI-style config files. Files are loaded in order, with later files overriding earlier ones:

1. `/usr/share/gnome-network-displays/config.ini` – Distro defaults
2. `/etc/gnome-network-displays/config.ini` – Admin settings
3. `~/.config/gnome-network-displays/config.ini` – User settings

### Example Config

```ini
[Protocols]
# WiFi Display P2P (Miracast over Wi-Fi Direct)
WfdP2pEnabled=true

# WiFi Display MICE (Miracast over Infrastructure)
WfdMiceEnabled=true

# Chromecast (Google Cast)
CcEnabled=true

# AirPlay protocol (Apple AirPlay 2 receivers)
ApEnabled=true
```

All protocols are enabled by default if no config file is present.

## Project Structure

```
src/
├── app/                    # Standalone application
├── daemon/                 # Background daemon (sink discovery & session management)
├── client/                 # Lightweight UI client
├── stream/                 # Streaming helper process
├── wfd/                    # Wi-Fi Display / Miracast protocol implementation
├── cc/                     # Chromecast protocol implementation
├── ap/                     # AirPlay protocol implementation
├── daemon/nd-manager.c     # Core sink/provider manager
├── nd-sink.c/h             # Sink interface
├── nd-provider.c/h         # Provider interface
├── nd-wfd-p2p-*            # Wi-Fi Display P2P provider/sink
├── nd-wfd-mice-*           # MICE provider/sink (Avahi backend)
├── nd-sd-wfd-mice-*        # MICE provider (systemd-resolved backend)
├── nd-cc-*                 # Chromecast provider/sink (Avahi backend)
├── nd-sd-cc-*              # Chromecast provider (systemd-resolved backend)
├── nd-ap-*                 # AirPlay protocol provider/sink
└── nd-dummy-*              # Dummy sinks for testing
```

## D-Bus Interfaces

- `org.gnome.NetworkDisplays.Manager` – Daemon interface for sink discovery and session control
- `org.gnome.NetworkDisplays.Stream` – Stream process interface
- `org.gnome.NetworkDisplays.StreamManager` – Stream session management

## Environment Variables

### Testing & Debugging

| Variable | Description |
|----------|-------------|
| `NETWORK_DISPLAYS_DUMMY` | Enable dummy sink for testing |
| `G_MESSAGES_DEBUG=all` | Enable verbose debug logging |
| `GST_DEBUG=*:5` | Enable GStreamer debug output |

### Stream Binary

Additional Environment Variables for the Stream binary:

| Variable | Description |
|----------|-------------|
| `ND_STREAM_ID` | Short identifier for the stream app |
| `ND_DISPLAY_NAME` | Display name (for logging) |
| `ND_IP` | IP address of the network display |
| `ND_P2PMAC` | P2P MAC address |
| `ND_PROTOCOL` | Internal protocol number (see below) |

**Protocol Values:**

| Value | Protocol |
|-------|----------|
| `1` | Dummy Miracast (for testing) |
| `2` | Dummy Chromecast (for testing) |
| `3` | Wi-Fi Display (Miracast P2P) |
| `4` | MICE (Miracast over Infrastructure) |
| `5` | Chromecast |
| `6` | AirPlay protocol |

**Resolution Control:**

You can override the default resolution using environment variables:

| Variable | Description |
|----------|-------------|
| `ND_WIDTH` | Desired width in pixels (0 for auto) |
| `ND_HEIGHT` | Desired height in pixels (0 for auto) |
| `ND_FREQUENCY` | Desired refresh rate in Hz (e.g., 60.00) |

## Testing

### Dummy Sink Mode

For testing without real hardware, run with the `NETWORK_DISPLAYS_DUMMY` environment variable:

```bash
NETWORK_DISPLAYS_DUMMY=1 gnome-network-displays
```

This creates dummy sinks that accept connections on localhost. For Miracast, connect with any RTSP client:
```
rtsp://localhost:7236/wfd1.0
```

### Manual Stream Testing

You can manually start the stream process to test streaming to a specific display without using the daemon. This is useful for debugging or scripting.

**URI Format:**
```
gnome-network-displays://sink?protocol=<N>&name=<display_name>&ip=<ip_address>
```

**Examples:**

Stream to a MICE display at 192.168.1.100:
```bash
G_MESSAGES_DEBUG=all ND_STREAM_ID=a1b2c3d4 \
/usr/libexec/network-displays-stream 'gnome-network-displays://sink?protocol=4&name=Living%20Room%20TV&ip=192.168.1.100'
```

Stream to a Chromecast display at 192.168.1.50:
```bash
G_MESSAGES_DEBUG=all ND_STREAM_ID=cc50abcd \
/usr/libexec/network-displays-stream 'gnome-network-displays://sink?protocol=5&name=Office%20Chromecast&ip=192.168.1.50'
```

Example with custom resolution:
```bash
G_MESSAGES_DEBUG=all ND_STREAM_ID=tv100abc ND_WIDTH=1280 ND_HEIGHT=720 ND_FREQUENCY=60.00 \
/usr/libexec/network-displays-stream 'gnome-network-displays://sink?protocol=4&name=TV&ip=192.168.1.100'
```

## Debugging

To debug, run with `G_MESSAGES_DEBUG=all`.

To run the daemon from a build tree, point it at the stream binary built next to it:
```bash
ND_STREAM_BINARY=$PWD/_build/src/network-displays-stream _build/src/network-displays-daemon
```

### Discovery Issues

If devices aren't being discovered:

#### mDNS

If your computer cannot discover or resolve any mDNS records for displays, GNOME Network Dispays won't be able to show them either. If these commands show no output, the issue is with your network. 

With avahi, check:
```bash
# Browse and resolve Miracast mDNS Records
avahi-browse -rt _display._tcp

# Browse and resolve Chromecast mDNS Records
avahi-browse -rt _googlecast._tcp

# Browse and resolve AirPlay protocol mDNS Records
avahi-browse -rt _airplay._tcp
```

With resolved, check:
```bash
# NOTE: You need to pass the correct ifindex (check with `ip link`, often 2 for wifi)

# Browse Miracast mDNS Records
varlinkctl call --more unix:/run/systemd/resolve/io.systemd.Resolve   io.systemd.Resolve.BrowseServices   '{"domain":"local","type":"_display._tcp","ifindex":2,"flags":0}'

# Resolve Miracast mDNS Record
varlinkctl call /run/systemd/resolve/io.systemd.Resolve io.systemd.Resolve.ResolveService '{"name": "DISCOVERED_NAME", "type": "_display._tcp", "domain": "local"}'

# Browse Chromecast
varlinkctl call --more unix:/run/systemd/resolve/io.systemd.Resolve   io.systemd.Resolve.BrowseServices   '{"domain":"local","type":"_googlecast._tcp","ifindex":2,"flags":0}'

# Resolve Chromcest
varlinkctl call /run/systemd/resolve/io.systemd.Resolve io.systemd.Resolve.ResolveService '{"name": "DISCOVERED_NAME", "type": "_googlecast._tcp", "domain": "local"}'

```

#### WiFi P2P

1. **Check NetworkManager:**
   ```bash
   nmcli device
   ```
   Verify your WiFi device and a corresponding `p2p-dev-X` device are listed and managed.

2. **Check P2P device support:**
   ```bash
   iw dev
   ```
   Look for an `Unnamed/non-netdev interface` with type `P2P-device`.

3. **Verify wpa_supplicant P2P support:**
   ```bash
   sudo gdbus call --system --dest fi.w1.wpa_supplicant1 \
     --object-path /fi/w1/wpa_supplicant1 \
     --method org.freedesktop.DBus.Properties.Get \
     fi.w1.wpa_supplicant1 Capabilities
   ```
   Ensure `p2p` is in the capabilities list. If not, wpa_supplicant was compiled without `CONFIG_P2P`.

4. **Verify WiFi Display support:**
   ```bash
   sudo gdbus call --system --dest fi.w1.wpa_supplicant1 \
     --object-path /fi/w1/wpa_supplicant1 \
     --method org.freedesktop.DBus.Properties.Get \
     fi.w1.wpa_supplicant1 WFDIEs
   ```
   If this returns an error, wpa_supplicant was compiled without `CONFIG_WIFI_DISPLAY`.

5. **Force WFD Information Elements early:**
   ```bash
   sudo gdbus call --system --dest fi.w1.wpa_supplicant1 \
     --object-path /fi/w1/wpa_supplicant1 \
     --method org.freedesktop.DBus.Properties.Set \
     fi.w1.wpa_supplicant1 WFDIEs \
     "<@ay [0x00, 0x00, 0x06, 0x00, 0x10, 0x1c, 0x44, 0x00, 0x32]>"
   ```

**P2P Group Establishment:**

Look for these log messages with `G_MESSAGES_DEBUG=all`:
```
Got state change notification from streaming sink to state ND_SINK_STATE_WAIT_P2P
[...]
Got state change notification from streaming sink to state ND_SINK_STATE_WAIT_SOCKET
```
Both messages indicate successful P2P group creation.

**Network Configuration:**

- Check that firewalls aren't blocking DHCP or RTSP connections

**Packet Capture:**

Capture P2P traffic for debugging:
```bash
# As root, wait for P2P interface and capture:
interface=""; while [ -z "$interface" ]; do 
  interface=$(ls /sys/class/net/ | grep -- p2p-)
  sleep 0.1
done
echo "Capturing on $interface"
tcpdump -i "$interface" -w /tmp/p2p-connection-dump.pcap
```

Then analyze with Wireshark.

### RTSP Stream Issues

If streaming starts but fails or stops unexpectedly:

1. Run with `G_MESSAGES_DEBUG=all` and look for errors
2. Capture the RTSP traffic with tcpdump/Wireshark
3. Enable GStreamer debugging: `GST_DEBUG=*:5`
4. Try connecting multiple times – some issues are intermittent

## Contributing

Contributions are welcome! Please submit merge requests to the [GNOME GitLab](https://gitlab.gnome.org/GNOME/gnome-network-displays).

## License

GNOME Network Displays is licensed under the GPL-3.0-or-later license.
