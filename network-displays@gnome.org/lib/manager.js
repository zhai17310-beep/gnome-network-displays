// SPDX-License-Identifier: GPL-3.0-or-later

import Gio from 'gi://Gio';
import GObject from 'gi://GObject';

const BUS_NAME = 'org.gnome.NetworkDisplays.Manager';
const OBJECT_PATH = '/org/gnome/NetworkDisplays/Manager';

/* The members of src/org.gnome.NetworkDisplays.Manager.xml that the quick
 * settings menu uses; keep in sync with that file. Each Displays entry carries
 * its own state semantics (state-name, streaming, connecting), so the menu
 * never has to mirror the daemon's state machine. */
const ManagerInterface = `
<node>
  <interface name="org.gnome.NetworkDisplays.Manager">
    <property name="Displays" type="aa{sv}" access="read"/>
    <property name="HasProviders" type="b" access="read"/>
    <property name="WfdP2pEnabled" type="b" access="readwrite"/>
    <property name="Discovering" type="b" access="read"/>
    <method name="RequestDiscovery">
      <arg name="requested" type="b" direction="in"/>
    </method>
    <method name="StartStream">
      <arg name="sink_uuid" type="s" direction="in"/>
      <arg name="width" type="u" direction="in"/>
      <arg name="height" type="u" direction="in"/>
      <arg name="frequency" type="d" direction="in"/>
      <arg name="stream_unit_name" type="s" direction="out"/>
    </method>
    <method name="StopStream">
      <arg name="stream_unit_name" type="s" direction="in"/>
    </method>
  </interface>
</node>`;

/* The daemon as the quick setting sees it: available or not, plus the handful
 * of properties and calls the menu needs. Emits ::changed whenever either the
 * daemon's presence or its published state moves. */
export const DisplayManager = GObject.registerClass({
    Signals: {'changed': {}},
}, class DisplayManager extends GObject.Object {
    _init() {
        super._init();

        this._proxy = null;
        this._cancellable = new Gio.Cancellable();

        const ifaceInfo = Gio.DBusNodeInfo.new_for_xml(ManagerInterface)
            .lookup_interface(BUS_NAME);

        /* DO_NOT_AUTO_START: the quick setting reflects a daemon that is
         * already running; enabling the extension must never start one. */
        Gio.DBusProxy.new(
            Gio.DBus.session,
            Gio.DBusProxyFlags.DO_NOT_AUTO_START,
            ifaceInfo,
            BUS_NAME,
            OBJECT_PATH,
            BUS_NAME,
            this._cancellable,
            (source, result) => this._onProxyReady(result));
    }

    destroy() {
        this._cancellable.cancel();
        this._cancellable = null;

        if (this._proxy) {
            this._proxy.disconnectObject(this);
            this._proxy = null;
        }
    }

    _onProxyReady(result) {
        try {
            this._proxy = Gio.DBusProxy.new_finish(result);
        } catch (e) {
            if (!e.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.CANCELLED))
                console.error(`Network Displays: could not watch the daemon: ${e.message}`);
            return;
        }

        /* The proxy tracks the name owner itself: it drops its property cache
         * and notifies g-name-owner when the daemon goes away, and re-reads
         * every property before notifying when it comes back — so by the time
         * the tile is shown again its state is already current. */
        this._proxy.connectObject(
            'g-properties-changed', () => this.emit('changed'),
            'notify::g-name-owner', () => this.emit('changed'),
            this);

        this.emit('changed');
    }

    /* Whether the daemon is running right now. A proxy with no name owner is a
     * perfectly healthy proxy for a service that is not there. */
    get available() {
        return this._proxy !== null && this._proxy.g_name_owner !== null;
    }

    get displays() {
        if (!this.available)
            return [];

        return this._proxy.Displays ?? [];
    }

    get hasProviders() {
        return this.available && this._proxy.HasProviders;
    }

    get wfdP2pEnabled() {
        return this.available && this._proxy.WfdP2pEnabled;
    }

    /* Whether displays are being looked for on some client's request. */
    get discovering() {
        return this.available && this._proxy.Discovering;
    }

    /* The daemon keeps this request per client, and drops it when the shell
     * leaves the bus. */
    requestDiscovery(requested) {
        if (!this.available)
            return;

        this._proxy.RequestDiscoveryRemote(requested, (returnValue, error) => {
            if (error && !error.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.CANCELLED))
                console.error(`Network Displays: could not request discovery: ${error.message}`);
        }, this._cancellable);
    }

    startStream(uuid) {
        if (!this.available)
            return;

        /* Zero width, height and frequency: let the daemon pick, the way the
         * client's automatic resolution does. */
        this._proxy.StartStreamRemote(uuid, 0, 0, 0.0, (returnValue, error) => {
            if (error && !error.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.CANCELLED))
                console.error(`Network Displays: could not start streaming: ${error.message}`);
        }, this._cancellable);
    }

    stopStream(streamUnitName) {
        if (!this.available)
            return;

        this._proxy.StopStreamRemote(streamUnitName, (returnValue, error) => {
            if (error && !error.matches(Gio.IOErrorEnum, Gio.IOErrorEnum.CANCELLED))
                console.error(`Network Displays: could not stop streaming: ${error.message}`);
        }, this._cancellable);
    }
});
