// SPDX-License-Identifier: GPL-3.0-or-later

import Clutter from 'gi://Clutter';
import GObject from 'gi://GObject';
import St from 'gi://St';

import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import {Spinner} from 'resource:///org/gnome/shell/ui/animation.js';
import {gettext as _} from 'resource:///org/gnome/shell/extensions/extension.js';

import {unpackKey} from './util.js';

/* One display in the menu: activating it starts a stream, and while it streams
 * a stop button rides along on the right. */
export const DisplayMenuItem = GObject.registerClass(
class DisplayMenuItem extends PopupMenu.PopupBaseMenuItem {
    _init(display, manager) {
        super._init();

        this._manager = manager;
        this._uuid = unpackKey(display, 'uuid', '');
        this._streaming = unpackKey(display, 'streaming', false);
        this._connecting = unpackKey(display, 'connecting', false);
        this._streamUnitName = unpackKey(display, 'stream-unit-name', '');

        this.add_child(new St.Icon({
            icon_name: 'screen-shared-symbolic',
            style_class: 'popup-menu-icon',
        }));

        const labels = new St.BoxLayout({
            orientation: Clutter.Orientation.VERTICAL,
            x_expand: true,
        });
        this.add_child(labels);

        /* The daemon publishes an empty name rather than omitting the key. */
        labels.add_child(new St.Label({
            text: unpackKey(display, 'display-name', '') || _('Unknown Display'),
        }));

        /* The daemon publishes the label for its own state, so the menu shows
         * what the client shows without repeating the state table. */
        const stateName = unpackKey(display, 'state-name', '');
        if (stateName) {
            labels.add_child(new St.Label({
                text: stateName,
                style_class: 'device-subtitle',
            }));
        }

        /* A real spinner, not a process-working-symbolic icon: that icon ships
         * inside GTK's own resources and does not resolve in the shell. */
        if (this._connecting) {
            const spinner = new Spinner(16, {hideOnStop: true});
            this.add_child(spinner);
            spinner.play();
        }

        if (this._streaming) {
            const stopButton = new St.Button({
                style_class: 'icon-button',
                child: new St.Icon({
                    icon_name: 'media-playback-stop-symbolic',
                    style_class: 'popup-menu-icon',
                }),
            });
            stopButton.connect('clicked',
                () => this._manager.stopStream(this._streamUnitName));
            this.add_child(stopButton);
        }
    }

    activate(event) {
        if (!this._streaming && !this._connecting)
            this._manager.startStream(this._uuid);

        super.activate(event);
    }
});
