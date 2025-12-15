// SPDX-License-Identifier: GPL-3.0-or-later

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

import {DisplayManager} from './lib/manager.js';
import {NetworkDisplaysIndicator} from './lib/indicator.js';

export default class NetworkDisplaysExtension extends Extension {
    enable() {
        this._manager = new DisplayManager();
        this._indicator = new NetworkDisplaysIndicator(this._manager);

        Main.panel.statusArea.quickSettings.addExternalIndicator(this._indicator);
    }

    disable() {
        this._indicator.destroy();
        this._indicator = null;

        this._manager.destroy();
        this._manager = null;
    }
}
