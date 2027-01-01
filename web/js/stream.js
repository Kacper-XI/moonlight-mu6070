// Runs a stream from "launch this app" until it has ended and the native side is torn down.
(function () {
    'use strict';

    var NO_VIDEO_TIMEOUT = 20000;
    var NO_VIDEO_TIMEOUT_LOW_LATENCY = 8000;     // There is another way to try after this one

    // If a launch was aborted before the stream connected, Sunshine holds on to it for 10 seconds
    // and turns away everything else at the RTSP handshake, which takes no time. Try again until then.
    var RETRY_DELAY = 2000;
    var MAX_RETRIES = 6;

    var F15 = 126;

    var ERRORS = {
        '-100': 'No video arrived from the PC. Its firewall is probably blocking Sunshine (UDP ports 47998 to 48000).',
        '-101': 'The network is too slow for this bitrate. Lower the bitrate in Settings or use a network cable.',
        '-102': 'The PC ended the stream right after it started. Restart Sunshine and check its log.',
        '-103': 'The PC is showing copy protected content, which can\u2019t be streamed.',
        '-104': 'The PC had a problem encoding the video. Try a different resolution.'
    };

    var current = null; // { host, app, onEnd, ... } while a stream exists
    var menuLayer = null;
    var statsOn = false;

    function setLoading(text, detail) {
        ML.toggle(ML.$('loading'), 'active', text !== null);
        if (text !== null) {
            ML.$('loading-text').textContent = text;
            ML.$('loading-detail').textContent = detail || '';
        }
    }

    // Statistics ------------------------------------------------------------------------------
    function setStats(on) {
        statsOn = on;
        ML.toggle(ML.$('stats'), 'active', on);
        ML.$('stats').textContent = 'Collecting statistics\u2026';
        ML.native.call('setStats', [on ? '1' : '0']);
        ML.$('stream-menu').querySelector('[data-action=stats]').textContent = on ? 'Hide statistics' : 'Show statistics';
    }

    ML.native.on('stats', function (json) {
        if (!statsOn || !current) return;
        var s = JSON.parse(json);
        var plane = current.renderer === 'plane';
        var path = { gl: 'standard', compositor: 'fast', plane: 'direct' }[current.renderer];
        var lines = [
            current.width + 'x' + current.height + ' ' + current.fps + ' fps, ' + path + ' video path',
            'Received   ' + s.rx.toFixed(1) + ' fps, ' + s.mbps.toFixed(1) + ' Mbps',
            'Lost       ' + s.lost + ' frames'
        ];
        if (!plane) {
            lines.push('Decoder    ' + s.decoded.toFixed(1) + ' fps, ' + s.decodeMs.toFixed(1) + ' ms, ' + current.decoderMode);
            lines.push('Shown      ' + s.rendered.toFixed(1) + ' fps, ' + s.paintMs.toFixed(1) + ' ms, ' + s.skipped + ' skipped');
        } else if (typeof s.planeLagMs === 'number' && s.planeLagMs >= 0) {
            lines.push('Player     ' + s.planeLagMs + ' ms buffer' + (current.decoderMode ? ', ' + current.decoderMode : ''));
        }
        lines.push('PC encode  ' + (s.hostMs ? s.hostMs.toFixed(1) + ' ms' : 'n/a'));
        lines.push('Network    ' + (s.rtt >= 0 ? s.rtt + ' ms round trip, ' : '') + s.assemblyMs.toFixed(1) + ' ms per frame');
        if (s.audioLost || s.audioGaps || s.audioSkipped) {
            lines.push('Sound      ' + s.audioLost + ' lost, ' + s.audioGaps + ' gaps, ' + s.audioSkipped + ' skipped');
        }
        ML.$('stats').textContent = lines.join('\n');
    });

    // In-stream menu --------------------------------------------------------------------------
    function openMenu() {
        if (menuLayer || !current || !current.visible) return;
        releaseKeys();
        ML.native.post('pauseGamepads', [1]);
        ML.$('stream-menu-title').textContent = current.app.title;
        ML.$('stream-menu').classList.add('active');
        menuLayer = {
            root: ML.$('stream-menu'),
            back: closeMenu,
            key: function (name) {
                if (name === 'play') setStats(!statsOn);
                return name === 'play';
            }
        };
        ML.nav.push(menuLayer);
    }

    function closeMenu() {
        if (!menuLayer) return;
        ML.$('stream-menu').classList.remove('active');
        ML.nav.pop(menuLayer);
        menuLayer = null;
        if (document.activeElement) document.activeElement.blur();
        ML.native.post('pauseGamepads', [0]);
    }

    var ACTIONS = {
        resume: closeMenu,
        stats: function () {
            setStats(!statsOn);
        },
        escape: function () {
            closeMenu();
            ML.native.post('sendKey', [27, 1, 0]);
            setTimeout(function () { ML.native.post('sendKey', [27, 0, 0]); }, 50);
        },
        disconnect: function () { ML.stream.stop(false); },
        quit: function () { ML.stream.stop(true); }
    };
    ML.$('stream-menu').addEventListener('click', function (e) {
        var action = e.target.getAttribute('data-action');
        if (action) ACTIONS[action]();
    });
    ML.native.on('menuChord', function () {
        if (menuLayer) closeMenu();
        else openMenu();
    });

    // Keys: the remote's direction pad (and any keyboard) goes to the PC ------------------------
    var keysDown = {};

    function releaseKeys() {
        Object.keys(keysDown).forEach(function (code) {
            ML.native.post('sendKey', [parseInt(code, 10), 0, 0]);
        });
        keysDown = {};
    }

    function captureKey(e, down) {
        if (menuLayer) return false;
        if (e.keyCode > 255) {
            if (down) {
                if (e.keyCode === 10009) {
                    if (current.visible) openMenu();
                    else ML.stream.stop(false);
                } else if (e.keyCode === 10252 || e.keyCode === 415) {
                    setStats(!statsOn);
                } else if (e.keyCode === 403) {
                    ML.stream.stop(false);
                } else {
                    return false;
                }
            }
            return true;
        }
        if (!current.visible) {
            if (down && e.keyCode === 27) ML.stream.stop(false);
            return true;
        }
        if (down && e.keyCode === 19) { // The remote's Pause key shares its code with Pause/Break
            setStats(!statsOn);
            return true;
        }
        if (e.repeat || !!keysDown[e.keyCode] === down) return true;
        if (down) keysDown[e.keyCode] = true;
        else delete keysDown[e.keyCode];
        ML.native.post('sendKey', [e.keyCode, down ? 1 : 0,
            (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0)]);
        return true;
    }

    // Controllers: the native side reads them itself. This is the backup for firmwares that only
    // show them to the page.
    var lastPads = '';

    function forwardGamepads() {
        var pads = navigator.getGamepads ? navigator.getGamepads() : null;
        var anyConnected = false;
        var i;
        var pad;
        for (i = 0; i < 4; i++) {
            pad = pads && pads[i];
            if (pad && pad.connected !== false) {
                anyConnected = true;
                break;
            }
        }
        if (!anyConnected) {
            if (lastPads === '') return;
            lastPads = '';
            ML.native.post('gamepads', [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
            return;
        }
        var message = [];
        for (i = 0; i < 4; i++) {
            pad = pads[i];
            if (!pad || pad.connected === false) {
                message.push(0, 0, 0);
                continue;
            }
            message.push(1, pad.buttons.length);
            for (var b = 0; b < pad.buttons.length; b++) message.push(pad.buttons[b].value);
            message.push(pad.axes.length);
            for (var a = 0; a < pad.axes.length; a++) message.push(pad.axes[a]);
        }
        var key = message.join();
        if (key !== lastPads) {
            lastPads = key;
            ML.native.post('gamepads', message);
        }
    }

    // The browser confirms a drawn frame only after its next page update, and there is no update
    // without a change to the page. When the TV is a moment too late with a frame, that costs a
    // whole refresh. A change in every refresh keeps them coming.
    var pulse = false;

    function keepUpdating() {
        pulse = !pulse;
        ML.$('pulse').style.transform = pulse ? 'translateX(1px)' : 'none';
    }

    // Lifecycle -------------------------------------------------------------------------------
    ML.native.on('stage', function (name) {
        if (current && !current.stopping) ML.$('loading-detail').textContent = name;
    });
    ML.native.on('stageFailed', function (details) {
        var parts = details.split('|');
        if (!current || current.stopping || current.fallback || current.error) return;
        if (/RTSP/.test(parts[2]) && Date.now() - current.nativeStart < 3000 && current.retries < MAX_RETRIES) {
            current.retry = true;
            return;
        }
        current.error = 'Connecting failed at \u201c' + parts[2] + '\u201d (error ' + parts[0] + '). ' +
            'Make sure that the firewall on the PC allows Sunshine.';
    });
    ML.native.on('dialog', function (message) {
        if (current && !current.error) current.error = message;
    });
    ML.native.on('decoderUnavailable', function (code) {
        if (current) {
            current.error = 'The TV didn\u2019t hand out its video decoder (error ' + code + '). ' +
                'Close other apps, or hold the power button on the remote until the TV restarts, then try again.';
        }
    });
    // Falling back: the stream ends, and finish() starts it again with one setting changed
    var notice = null;     // Explains that once the picture is there
    function useStandard(message) {
        return function () {
            ML.settings.values.renderer = 'gl';
            notice = message;
        };
    }

    function useNormalDecoding() {
        ML.settings.values.lowLatency = false;
        notice = 'Low-delay decoding doesn\u2019t work on this TV, so it\u2019s off now.';
    }

    function restartWith(fallback) {
        current.fallback = fallback;
        ML.native.call('stopRequest');
    }

    ML.native.on('planeUnsupported', function (code) {
        if (!current) return;
        current.fallback = useStandard('This TV doesn\u2019t support the direct video path (' +
            (code === '0' ? 'no low-latency player' : 'error ' + code) + '). Switched to Standard.');
    });
    ML.native.on('compositorUnsupported', function () {
        // The native side already carries on with the standard path
        if (current) current.renderer = 'gl';
        useStandard('This TV doesn\u2019t support the fast video path. Switched to Standard.')();
        ML.settings.save();
        ML.settings.render();
    });
    ML.native.on('decoderMode', function (mode) {
        if (current) current.decoderMode = mode;
    });
    ML.native.on('decoderFailed', function (code) {
        if (!current || current.stopping || current.fallback) return;
        if (current.lowLatency) {
            restartWith(useNormalDecoding);
        } else {
            current.error = 'The TV\u2019s video decoder stopped (error ' + code + ').';
            ML.stream.stop(false);
        }
    });
    ML.native.on('planeActive', function () {
        document.documentElement.classList.add('plane');
    });
    ML.native.on('network', function (state) {
        ML.toggle(ML.$('network-warning'), 'active', !!current && state === 'poor');
    });
    ML.native.on('connected', function () {
        if (!current) return;
        lastPads = '';
        current.connected = true;
        // While the PC's monitors sleep, Windows stops updating its desktop and only about 20 pictures a
        // second arrive. Controllers don't wake them, but any key does. This one has no function.
        ML.native.post('sendKey', [F15, 1, 0]);
        ML.native.post('sendKey', [F15, 0, 0]);
        current.watchdog = setTimeout(function () {
            if (!current || current.visible || current.stopping || current.fallback) return;
            if (current.lowLatency && current.renderer !== 'plane') {
                restartWith(useNormalDecoding);
                return;
            }
            current.error = 'Connected, but no picture appeared. Try 720p or the other video path in Settings.';
            ML.stream.stop(false);
        }, current.lowLatency && current.renderer !== 'plane' ? NO_VIDEO_TIMEOUT_LOW_LATENCY : NO_VIDEO_TIMEOUT);
    });
    ML.native.on('displayVideo', function () {
        if (!current || current.stopping) return;
        clearTimeout(current.watchdog);
        current.visible = true;
        setLoading(null);
        ML.$('stage').classList.add('show');
        if (ML.settings.values.stats) setStats(true);
        ML.toast(notice || 'Press Back on the remote for the menu, or Start + Select + L1 + R1 on a controller', notice ? 8000 : 5000);
        notice = null;
    });
    ML.native.on('streamTerminated', function (code) {
        if (!current) return;
        var session = current;
        if (session.retry && !session.stopping) {
            retryLater(session);
            return;
        }
        if (!session.error && !session.stopping && ERRORS[code]) session.error = ERRORS[code];
        else if (!session.error && !session.stopping && code !== '0') session.error = 'The connection was lost (code ' + code + ').';
        finish(session);
    });
    ML.native.on('crash', function () {
        if (current) {
            // The page has to be reloaded to get a new module
            ML.store.set('crashed', true);
        }
        location.reload();
    });

    // Stays the current session in the meantime, so that Back still works
    function retryLater(session) {
        session.native = false;
        ML.$('loading-detail').textContent = 'The PC is still busy with the previous connection';
        session.retryTimer = setTimeout(function () {
            session.retryTimer = null;
            session.host.refresh().then(function () {
                if (session.stopping) finish(session);
                else begin(session.host, session.app, session.onEnd, session.retries + 1);
            }, function () {
                session.error = session.host.name + ' doesn\u2019t answer anymore.';
                finish(session);
            });
        }, RETRY_DELAY);
    }

    function finish(session) {
        clearTimeout(session.watchdog);
        closeMenu();
        current = null;
        keysDown = {};
        ML.nav.capture = null;
        document.documentElement.classList.remove('plane');
        ML.$('stage').classList.remove('show');
        ML.$('stats').classList.remove('active');
        ML.$('network-warning').classList.remove('active');
        if (statsOn) setStats(false);
        ML.tv.setScreenSaver(true);

        if (session.fallback && !session.stopping) {
            session.fallback();
            ML.settings.save();
            ML.settings.render();
            session.host.refresh().then(function () {
                ML.stream.start(session.host, session.app, session.onEnd);
            }, leave);
            return;
        }

        if (session.quit) {
            setLoading('Quitting ' + session.app.title);
            session.host.refresh().then(function () { return session.host.quit(); }).then(leave, function (error) {
                session.error = 'Unable to quit the game. ' + (error.message || '');
                leave();
            });
            return;
        }
        leave();

        function leave() {
            document.body.classList.remove('streaming');
            setLoading(null);
            session.onEnd(session.error || null);
        }
    }

    function begin(host, app, onEnd, retries) {
        var settings = ML.settings.values;
        var size = settings.resolution.split('x');
        var session = current = {
            host: host, app: app, onEnd: onEnd, retries: retries, renderer: settings.renderer,
            lowLatency: settings.lowLatency, decoderMode: '',
            width: parseInt(size[0], 10), height: parseInt(size[1], 10), fps: settings.fps
        };
        var keyId = new Int32Array(1);
        crypto.getRandomValues(keyId);
        var key = ML.randomHex(16);

        document.body.classList.add('streaming');
        setLoading((host.currentGame === app.id ? 'Resuming ' : 'Starting ') + app.title);
        if (document.activeElement) document.activeElement.blur();
        ML.nav.capture = captureKey;
        ML.tv.setScreenSaver(false);

        host.launch(app.id, {
            width: session.width, height: session.height, fps: session.fps,
            key: key, keyId: keyId[0],
            hostAudio: settings.hostAudio, optimize: settings.optimize,
            gamepadMask: ML.nav.gamepads().length ? (1 << ML.nav.gamepads().length) - 1 : 0
        }).then(function (sessionUrl) {
            if (session.stopping) {
                finish(session);
                return;
            }
            session.native = true;
            session.nativeStart = Date.now();
            var startArgs = [
                host.address, String(session.width), String(session.height), String(session.fps),
                String(settings.bitrate * 1000), key, String(keyId[0]),
                settings.mouse === 'locked' ? '1' : '0',
                host.appVersion, host.gfeVersion, sessionUrl, session.renderer,
                session.lowLatency ? '1' : '0'
            ];
            if (settings.codec && settings.codec !== 'auto') startArgs.push(settings.codec);
            ML.native.call('startRequest', startArgs);
        }, function (error) {
            if (!session.stopping) {
                session.error = error && error.message ? error.message : 'The PC didn\u2019t answer the request to start the app.';
            }
            finish(session);
        });
    }

    ML.stream = {
        active: function () { return !!current; },

        // The host has to be freshly refreshed. onEnd(errorMessage or null) runs once it's over.
        start: function (host, app, onEnd) {
            begin(host, app, onEnd, 0);
        },

        // quit: also end the game on the PC
        stop: function (quit) {
            if (!current || current.stopping) return;
            current.stopping = true;
            current.quit = quit;
            closeMenu();
            ML.$('stage').classList.remove('show');
            setLoading(quit ? 'Quitting ' + current.app.title : 'Disconnecting');
            // Without a native stream, whatever request is still running leads to finish()
            if (current.native) {
                ML.native.call('stopRequest');
            } else if (current.retryTimer) {
                clearTimeout(current.retryTimer);
                finish(current);
            }
        },

        // Once per display frame
        tick: function () {
            if (!current || !current.connected) return;
            forwardGamepads();
            if (current.renderer !== 'plane') keepUpdating();
        },

        keepUpdating: keepUpdating,

        menuOpen: function () { return !!menuLayer; }
    };
})();
