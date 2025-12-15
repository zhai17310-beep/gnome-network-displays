// SPDX-License-Identifier: GPL-3.0-or-later

import GLib from 'gi://GLib';
import GObject from 'gi://GObject';

import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import * as QuickSettings from 'resource:///org/gnome/shell/ui/quickSettings.js';
import {Spinner} from 'resource:///org/gnome/shell/ui/animation.js';
import {gettext as _} from 'resource:///org/gnome/shell/extensions/extension.js';

import {DisplayMenuItem} from './displayMenuItem.js';
import {unpackKey} from './util.js';

const CLIENT_DESKTOP_ID = 'org.gnome.NetworkDisplays.Client.desktop';

const NetworkDisplaysToggle = GObject.registerClass(
class NetworkDisplaysToggle extends QuickSettings.QuickMenuToggle {
    _init(manager) {
        super._init({
            title: _('Screencast'),
            iconName: 'screen-shared-symbolic',
            toggleMode: false,
            /* Start hidden. Reaching the daemon takes a round trip, and a tile
             * that defaults to visible flashes into the panel on every login
             * and unlock before it can be hidden again. */
            visible: false,
        });

        this._manager = manager;
        this._discovering = false;
        this._spinning = false;
        this._rendered = null;
        this._syncId = 0;

        this._scanningSpinner = new Spinner(16, {hideOnStop: true});

        this.menu.setHeader('screen-shared-symbolic', _('Network Displays'));
        this.menu.addHeaderSuffix(this._scanningSpinner);

        this._displaySection = new PopupMenu.PopupMenuSection();
        this.menu.addMenuItem(this._displaySection);
        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());
        this.menu.addSettingsAction(_('Settings'), CLIENT_DESKTOP_ID);

        this.menu.connect('open-state-changed', () => this._syncState());
        manager.connectObject('changed', () => this._onManagerChanged(), this);

        this._onManagerChanged();
    }

    vfunc_clicked() {
        this.menu.open();
    }

    destroy() {
        if (this._syncId)
            GLib.source_remove(this._syncId);
        this._syncId = 0;

        /* Discovery is a daemon-side scan the menu asked for; leaving it on
         * would keep Wi-Fi P2P scanning with nothing left to show it in. */
        if (this._discovering)
            this._manager.setDiscovering(false);
        this._discovering = false;

        /* The menu comes from QuickSettingsItem, which never destroys it, and
         * it is parented to the quick settings overlay rather than to the
         * tile — so it outlives the tile unless it is destroyed here. */
        this.menu.destroy();

        super.destroy();
    }

    _onManagerChanged() {
        this._syncState();
        this._queueSync();
    }

    _syncState() {
        this._syncVisibility();
        this._syncDiscovering();
        this._setSpinning(this._discovering && this._manager.wfdP2pEnabled);
    }

    /* The whole point of the tile: with no daemon there is nothing to show, so
     * the tile leaves the grid entirely rather than sitting there disabled.
     * The grid skips invisible children when it assigns rows, so no gap is
     * left behind. The menu being open is the one exception — the popup is
     * bound to the tile's row, and hiding it would strand the menu. */
    _syncVisibility() {
        this.visible = this._manager.available || this.menu.isOpen;
    }

    _syncDiscovering() {
        if (!this._manager.available) {
            /* Nothing to turn off, and a daemon that comes back comes back
             * idle, so the next menu open re-arms it from scratch. */
            this._discovering = false;
            return;
        }

        const discovering = this.menu.isOpen;
        if (discovering === this._discovering)
            return;

        this._discovering = discovering;
        this._manager.setDiscovering(discovering);
    }

    /* Driven by the scan the menu asked for rather than by the daemon's
     * Discovering property: the Wi-Fi P2P provider duty-cycles that on and off
     * every few seconds, which would read as a blinking spinner. */
    _setSpinning(spinning) {
        if (spinning === this._spinning)
            return;

        this._spinning = spinning;

        if (spinning)
            this._scanningSpinner.play();
        else
            this._scanningSpinner.stop();
    }

    _queueSync() {
        if (this._syncId)
            return;

        /* Coalesce: the daemon republishes the whole Displays array on every
         * sink state change, and rebuilding the section straight from that
         * signal would destroy items the menu is still walking. */
        this._syncId = GLib.idle_add(GLib.PRIORITY_DEFAULT_IDLE, () => {
            this._syncId = 0;
            this._sync();
            return GLib.SOURCE_REMOVE;
        });
    }

    _sync() {
        const displays = this._manager.displays;
        const rendered = this._describe(displays);

        /* Most republished arrays say nothing new. Rebuilding anyway would
         * take the keyboard focus and any half-pressed row down with it. */
        if (rendered === this._rendered)
            return;
        this._rendered = rendered;

        this._displaySection.removeAll();

        if (!this._manager.available) {
            /* Only reachable with the menu open, which is the one moment the
             * tile outlives the daemon; an empty menu would look broken. */
            this._addPlaceholder(_('Network Displays is not running'));
            this._updateToggleState(null);
            return;
        }

        /* A stand-in for an empty list only: a display that is already
         * streaming stays listed even if the adapter it was found on went
         * away underneath it. */
        if (displays.length === 0) {
            this._addPlaceholder(this._manager.hasProviders
                ? _('No displays found')
                : _('No network adapter'));
        }

        let activeDisplay = null;
        for (const display of displays) {
            this._displaySection.addMenuItem(new DisplayMenuItem(display, this._manager));

            if (unpackKey(display, 'streaming', false) ||
                unpackKey(display, 'connecting', false))
                activeDisplay = display;
        }

        this._updateToggleState(activeDisplay);
    }

    /* Everything the menu renders, in one comparable string. */
    _describe(displays) {
        if (!this._manager.available)
            return 'unavailable';

        const entries = displays.map(display => [
            unpackKey(display, 'uuid', ''),
            unpackKey(display, 'display-name', ''),
            unpackKey(display, 'state-name', ''),
            unpackKey(display, 'streaming', false),
            unpackKey(display, 'connecting', false),
            unpackKey(display, 'stream-unit-name', ''),
        ].join(''));

        return [this._manager.hasProviders, ...entries].join('');
    }

    _addPlaceholder(text) {
        const placeholder = new PopupMenu.PopupMenuItem(text);
        placeholder.sensitive = false;
        this._displaySection.addMenuItem(placeholder);
    }

    _updateToggleState(display) {
        this.checked = display !== null;

        if (display === null) {
            this.subtitle = null;
            return;
        }

        if (!unpackKey(display, 'streaming', false)) {
            this.subtitle = _('Connecting…');
            return;
        }

        /* The daemon publishes an empty name rather than omitting the key. */
        this.subtitle = unpackKey(display, 'display-name', '') || _('Unknown Display');
    }
});

export const NetworkDisplaysIndicator = GObject.registerClass(
class NetworkDisplaysIndicator extends QuickSettings.SystemIndicator {
    _init(manager) {
        super._init();

        this._toggle = new NetworkDisplaysToggle(manager);
        this.quickSettingsItems.push(this._toggle);
    }

    destroy() {
        /* The tile lives in the quick settings grid, not inside the indicator,
         * so it has to be taken down by hand. */
        this._toggle.destroy();
        this._toggle = null;

        super.destroy();
    }
});
