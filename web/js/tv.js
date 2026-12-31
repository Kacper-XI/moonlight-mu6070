// The parts that only exist on the TV. Every call is optional so the app also runs in a browser.
(function () {
    'use strict';

    function attempt(fn, fallback) {
        try {
            var value = fn();
            return value === undefined ? fallback : value;
        } catch (e) {
            return fallback;
        }
    }

    ML.tv = {
        registerKeys: function () {
            ['MediaPlayPause', 'MediaPlay', 'MediaPause', 'ColorF0Red',
             '0', '1', '2', '3', '4', '5', '6', '7', '8', '9'].forEach(function (key) {
                attempt(function () { tizen.tvinputdevice.registerKey(key); });
            });
        },

        exit: function () {
            attempt(function () { tizen.application.getCurrentApplication().exit(); });
        },

        setScreenSaver: function (enabled) {
            attempt(function () {
                var state = webapis.appcommon.AppCommonScreenSaverState;
                webapis.appcommon.setScreenSaver(enabled ? state.SCREEN_SAVER_ON : state.SCREEN_SAVER_OFF);
            });
        },

        // Resolves with this TV's IPv4 address, or null
        localAddress: function () {
            var address = attempt(function () { return webapis.network.getIp(); }, null);
            if (address) return Promise.resolve(address);

            function query(property) {
                return new Promise(function (resolve) {
                    attempt(function () {
                        tizen.systeminfo.getPropertyValue(property, function (network) {
                            resolve(network.ipAddress || null);
                        }, function () { resolve(null); });
                        return true;
                    }) || resolve(null);
                });
            }
            return query('ETHERNET_NETWORK').then(function (wired) {
                return wired || query('WIFI_NETWORK');
            });
        },

        about: function () {
            var parts = [];
            function add(label, fn) {
                var value = attempt(fn);
                if (value) parts.push(label + value);
            }
            add('Moonlight ', function () { return tizen.application.getAppInfo().version; });
            add('TV ', function () { return webapis.productinfo.getRealModel(); });
            add('Tizen ', function () { return tizen.systeminfo.getCapability('http://tizen.org/feature/platform.version'); });
            add('Firmware ', function () { return webapis.productinfo.getFirmware(); });
            return parts.join('  \u00b7  ');
        }
    };
})();
