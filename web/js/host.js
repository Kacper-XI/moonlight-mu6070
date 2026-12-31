// Talking to Sunshine / GameStream hosts: server info, pairing, app list, launching, discovery.
(function () {
    'use strict';

    // All Moonlight clients share this ID, which lets them take over each other's sessions
    var CLIENT_ID = '0123456789ABCDEF';
    var CERT_MISMATCH = -100;

    function parse(xml) {
        var root = new DOMParser().parseFromString(xml, 'text/xml').documentElement;
        if (!root || root.nodeName !== 'root') throw new Error('Unexpected answer from the PC');
        return root;
    }

    function text(node, tag) {
        var element = node.getElementsByTagName(tag)[0];
        return element ? element.textContent.trim() : '';
    }

    // Sunshine reports errors in the XML with HTTP status 200
    function check(root) {
        var status = parseInt(root.getAttribute('status_code'), 10);
        if (status !== 200) {
            throw new Error(root.getAttribute('status_message') || 'The PC answered with error ' + status);
        }
        return root;
    }

    function Host(saved) {
        this.id = saved.id || '';
        this.name = saved.name || saved.address;
        this.address = saved.address;
        this.mac = saved.mac || '';
        this.serverKey = saved.serverKey || null;
        this.paired = false;
        this.online = false;
        this.checked = false;
        this.currentGame = 0;
        this.failures = 0;
        this.art = {};
    }

    Host.prototype = {
        toJSON: function () {
            return { id: this.id, name: this.name, address: this.address, mac: this.mac, serverKey: this.serverKey };
        },

        _request: function (path, query, options) {
            options = options || {};
            var url = (options.http ? 'http://' + this.address + ':47989' : 'https://' + this.address + ':47984') +
                path + '?uniqueid=' + CLIENT_ID + '&uuid=' + ML.randomHex(16);
            Object.keys(query || {}).forEach(function (key) {
                url += '&' + key + '=' + encodeURIComponent(query[key]);
            });
            return ML.native.call('openUrl', [url, options.http ? '' : this.serverKey || '', !!options.binary]);
        },

        _applyServerInfo: function (xml) {
            var root = check(parse(xml));
            var id = text(root, 'uniqueid');
            if (this.id && id !== this.id) throw new Error('A different PC answered at ' + this.address);

            this.id = id;
            this.name = text(root, 'hostname') || this.address;
            this.appVersion = text(root, 'appversion');
            this.gfeVersion = text(root, 'GfeVersion');
            // Without the pinned key we can't talk to it, whatever the PC says
            this.paired = text(root, 'PairStatus') === '1' && !!this.serverKey;
            // currentgame keeps the last game after it ended, so it only counts while busy
            this.currentGame = /_SERVER_BUSY$/.test(text(root, 'state')) ? parseInt(text(root, 'currentgame'), 10) || 0 : 0;
            var mac = text(root, 'mac');
            if (mac && mac !== '00:00:00:00:00:00') this.mac = mac;
        },

        refresh: function () {
            var self = this;
            function overHttp() {
                return self._request('/serverinfo', {}, { http: true }).then(function (xml) {
                    self._applyServerInfo(xml);
                    // Plain HTTP can't tell whether *we* are paired
                    self.paired = false;
                });
            }

            var request = !self.serverKey ? overHttp() :
                self._request('/serverinfo').then(function (xml) {
                    self._applyServerInfo(xml);
                }).catch(function (error) {
                    // Reinstalled host, or it forgot about us. See if it's there at all.
                    return overHttp().then(function () {
                        if (error === CERT_MISMATCH) self.serverKey = null;
                    });
                });

            return request.then(function () {
                self.failures = 0;
                self.online = true;
                self.checked = true;
            }, function (error) {
                // Tolerate one lost poll before declaring it offline
                if (++self.failures > 1 || !self.checked) self.online = false;
                self.checked = true;
                throw error;
            });
        },

        pair: function (pin) {
            var self = this;
            return ML.native.call('pair', [self.appVersion.split('.')[0], self.address, pin]).then(function (serverKey) {
                self.serverKey = serverKey;
                // The final step runs over HTTPS and proves that both sides have the right certificates
                return self._request('/pair', { devicename: 'roth', updateState: 1, phrase: 'pairchallenge' });
            }).then(function (xml) {
                if (text(check(parse(xml)), 'paired') !== '1') throw new Error('The PC rejected the pairing');
                self.paired = true;
            }).catch(function (error) {
                self.serverKey = null;
                self.paired = false;
                throw error;
            });
        },

        apps: function () {
            return this._request('/applist').then(function (xml) {
                return [].map.call(check(parse(xml)).getElementsByTagName('App'), function (node) {
                    return { id: parseInt(text(node, 'ID'), 10), title: text(node, 'AppTitle') };
                }).sort(function (a, b) {
                    return a.title.toLowerCase() < b.title.toLowerCase() ? -1 : 1;
                });
            });
        },

        // Resolves with an image URL. Kept for the lifetime of the app.
        boxArt: function (appId) {
            var self = this;
            if (!self.art[appId]) {
                self.art[appId] = self._request('/appasset', { appid: appId, AssetType: 2, AssetIdx: 0 }, { binary: true })
                    .then(function (buffer) {
                        return URL.createObjectURL(new Blob([buffer], { type: 'image/png' }));
                    });
                self.art[appId].catch(function () { delete self.art[appId]; });
            }
            return self.art[appId];
        },

        // Starts or resumes an app. Resolves with the RTSP session URL.
        launch: function (appId, options) {
            var resume = this.currentGame === appId;
            var query = {
                rikey: options.key,
                rikeyid: options.keyId,
                surroundAudioInfo: 0x30002, // Stereo: channel mask << 16 | channel count
                localAudioPlayMode: options.hostAudio ? 1 : 0
            };
            if (!resume) {
                query.appid = appId;
                query.additionalStates = 1;
                query.sops = options.optimize ? 1 : 0;
                query.remoteControllersBitmap = options.gamepadMask;
                query.gcmap = options.gamepadMask;
            }
            query.mode = options.width + 'x' + options.height + 'x' + options.fps;

            return this._request(resume ? '/resume' : '/launch', query).then(function (xml) {
                var root = check(parse(xml));
                if (text(root, resume ? 'resume' : 'gamesession') === '0') {
                    throw new Error('The PC could not start the app');
                }
                return text(root, 'sessionUrl0');
            });
        },

        quit: function () {
            var self = this;
            return self._request('/cancel').then(function (xml) {
                check(parse(xml));
                return self.refresh();
            }).then(function () {
                if (self.currentGame) throw new Error('The game was started by another device and can only be quit there');
            });
        },

        wake: function () {
            return ML.native.call('wake', [this.mac]);
        }
    };

    ML.Host = Host;

    // Looks for hosts on the TV's /24 network. Calls found(address) for each one.
    // progress(done, total) is called along the way. Resolves when finished.
    ML.discover = function (found, progress) {
        return ML.tv.localAddress().then(function (local) {
            var match = /^(\d+\.\d+\.\d+)\.(\d+)$/.exec(local || '');
            if (!match) return false;

            var queue = [];
            for (var i = 1; i < 255; i++) {
                if (i !== parseInt(match[2], 10)) queue.push(match[1] + '.' + i);
            }
            var total = queue.length, done = 0;

            function confirm(address) {
                var url = 'http://' + address + ':47989/serverinfo?uniqueid=' + CLIENT_ID;
                return ML.native.call('openUrl', [url, '', false]).then(function (xml) {
                    if (text(parse(xml), 'uniqueid')) found(address);
                }).catch(function () {});
            }

            // XMLHttpRequest is only used to find out quickly which addresses are silent. Any
            // other outcome, including a blocked cross-origin answer, is checked natively.
            function probe(address) {
                return new Promise(function (resolve) {
                    var xhr = new XMLHttpRequest();
                    xhr.open('GET', 'http://' + address + ':47989/serverinfo');
                    xhr.timeout = 1500;
                    xhr.ontimeout = resolve;
                    xhr.onload = xhr.onerror = function () { confirm(address).then(resolve); };
                    xhr.send();
                });
            }

            function worker() {
                var address = queue.shift();
                if (!address) return Promise.resolve();
                return probe(address).then(function () {
                    progress(++done, total);
                    return worker();
                });
            }

            var workers = [];
            for (var w = 0; w < 40; w++) workers.push(worker());
            return Promise.all(workers).then(function () { return true; });
        });
    };
})();
