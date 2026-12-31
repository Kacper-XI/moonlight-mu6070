(function () {
    'use strict';

    var POLL_INTERVAL = 5000;

    var hosts = [];
    var openHost = null; // The host whose apps are on screen
    var screenLayer = null;
    var scanning = false;

    // Screens ---------------------------------------------------------------------------------
    var SCREENS = {
        hosts: { back: confirmExit },
        apps: { back: showHosts, onFocus: scrollToApp },
        settings: ML.settings.layer
    };
    ML.settings.layer.back = showHosts;

    function show(name) {
        ['hosts', 'apps', 'settings'].forEach(function (id) {
            ML.toggle(ML.$('screen-' + id), 'active', id === name);
        });
        screenLayer = SCREENS[name];
        screenLayer.root = ML.$('screen-' + name);
        screenLayer.focused = null;
        screenLayer.name = name;
        ML.nav.setScreen(screenLayer);
    }

    function showHosts() {
        openHost = null;
        renderHosts();
        show('hosts');
    }

    function confirmExit() {
        ML.dialog({
            title: 'Close Moonlight?',
            buttons: [{ label: 'Close', action: ML.tv.exit }, { label: 'Stay' }]
        });
    }

    // Hosts -----------------------------------------------------------------------------------
    function saveHosts() {
        ML.store.set('hosts', hosts);
    }

    function describe(host) {
        if (!host.checked) return 'Checking\u2026';
        if (!host.online) return 'Offline';
        if (!host.paired) return 'Not paired yet';
        return host.currentGame ? 'Game running' : 'Ready';
    }

    // Cards are updated in place so that the focus doesn't jump while polling
    function renderHosts() {
        var list = ML.$('host-list');
        if (!hosts.length) {
            if (!list.querySelector('.empty')) {
                ML.clear(list);
                var empty = ML.el('div', 'empty');
                empty.innerHTML = 'No PCs yet. Install <b>Sunshine</b> on the gaming PC and make sure that it is on ' +
                    'the same network as this TV. It then shows up here.';
                list.appendChild(empty);
            }
            return;
        }
        var empty = list.querySelector('.empty');
        if (empty) list.removeChild(empty);

        hosts.forEach(function (host) {
            if (!host.card) {
                host.card = ML.el('div', 'host');
                var main = host.card.appendChild(ML.el('button', 'main focusable'));
                main.appendChild(ML.el('span', 'name'));
                var state = main.appendChild(ML.el('span', 'state'));
                state.appendChild(ML.el('i', 'dot'));
                state.appendChild(ML.el('span', 'state-text'));
                main.addEventListener('click', function () { openPc(host); });
                host.card.appendChild(ML.el('button', 'more focusable', 'Options'))
                    .addEventListener('click', function () { showHostOptions(host); });
            }
            if (!host.card.parentNode) list.appendChild(host.card);
            host.card.querySelector('.name').textContent = host.name;
            host.card.querySelector('.state-text').textContent = describe(host);
            ML.toggle(host.card, 'online', host.online);
            ML.toggle(host.card, 'offline', host.checked && !host.online);
        });
    }

    function pollHosts() {
        if (ML.stream.active() || !screenLayer || screenLayer.name !== 'hosts' || document.hidden) return;
        hosts.forEach(function (host) {
            if (host.polling) return;
            host.polling = true;
            function done() {
                host.polling = false;
                saveHosts();
                renderHosts();
            }
            host.refresh().then(done, done);
        });
    }

    // Adds a PC, or updates the address of one that we already know. Resolves with the host.
    function addHost(address) {
        var candidate = new ML.Host({ address: address });
        return candidate.refresh().then(function () {
            var known = hosts.filter(function (h) { return h.id === candidate.id; })[0];
            if (known) {
                known.address = address;
                known.failures = 0;
                // Bring its state up to date with a proper, authenticated request
                known.refresh().then(renderHosts, renderHosts);
            } else {
                hosts.push(candidate);
            }
            saveHosts();
            renderHosts();
            // The first PC is what everybody is waiting for, so go there
            if (!known && hosts.length === 1 && document.activeElement === ML.$('btn-add')) {
                ML.nav.focus(candidate.card.querySelector('.main'));
            }
            ML.nav.refresh();
            return known || candidate;
        });
    }

    function removeHost(host) {
        hosts.splice(hosts.indexOf(host), 1);
        if (host.card && host.card.parentNode) host.card.parentNode.removeChild(host.card);
        saveHosts();
        renderHosts();
        ML.nav.refresh();
    }

    function scan() {
        if (scanning) return;
        scanning = true;
        var status = ML.$('scan-status');
        status.textContent = 'Looking for PCs\u2026';
        ML.discover(function (address) {
            addHost(address).catch(function () {});
        }, function (done, total) {
            status.textContent = 'Looking for PCs\u2026 ' + Math.round(done / total * 100) + '%';
        }).then(function (ok) {
            scanning = false;
            status.textContent = ok ? '' : 'Unable to search this network. Add the PC by address.';
        }, function () {
            scanning = false;
            status.textContent = '';
        });
    }

    function showAddDialog() {
        var value = '';
        var body = ML.el('div');
        body.appendChild(ML.el('div', '', 'Enter the PC\u2019s IP address. The number keys on the remote work, too.'));
        var display = body.appendChild(ML.el('div', 'keypad-display', '\u00a0'));
        var pad = body.appendChild(ML.el('div', 'keypad'));

        function type(key) {
            if (key === 'delete') value = value.slice(0, -1);
            else if (value.length < 15) value += key;
            display.textContent = value || '\u00a0';
        }
        ['1', '2', '3', '4', '5', '6', '7', '8', '9', '.', '0', 'delete'].forEach(function (key) {
            pad.appendChild(ML.el('button', 'focusable', key === 'delete' ? 'Del' : key))
                .addEventListener('click', function () { type(key); });
        });

        var dialog = ML.dialog({
            title: 'Add PC',
            body: body,
            digit: type,
            buttons: [{
                label: 'Add',
                keepOpen: true,
                action: function () {
                    var valid = /^\d{1,3}(\.\d{1,3}){3}$/.test(value) &&
                        value.split('.').every(function (n) { return parseInt(n, 10) < 256; });
                    if (!valid) {
                        ML.toast('That isn\u2019t a complete IP address, like 192.168.1.20');
                        return;
                    }
                    ML.toast('Connecting to ' + value);
                    addHost(value).then(function (host) {
                        dialog.close();
                        ML.toast('Added ' + host.name);
                    }, function () {
                        ML.toast('No answer from ' + value + '. Is Sunshine running there?', 6000);
                    });
                }
            }, { label: 'Cancel' }]
        });
    }

    function showHostOptions(host) {
        var buttons = [];
        if (host.mac && !host.online) buttons.push({ label: 'Wake up', action: function () { wake(host); } });
        buttons.push({
            label: 'Remove', action: function () {
                removeHost(host);
                ML.toast('Removed ' + host.name);
            }
        });
        buttons.push({ label: 'Close' });
        ML.dialog({ title: host.name, body: host.address + '\n' + describe(host), buttons: buttons });
    }

    function wake(host) {
        host.wake();
        ML.toast('Waking up ' + host.name + '. This can take a minute.', 6000);
    }

    function openPc(host) {
        if (host.opening) return;
        host.opening = true;
        host.refresh().then(function () {
            host.opening = false;
            renderHosts();
            if (host.paired) showApps(host);
            else pair(host);
        }, function () {
            host.opening = false;
            renderHosts();
            var buttons = [{ label: 'OK' }];
            if (host.mac) buttons.unshift({ label: 'Wake up', action: function () { wake(host); } });
            ML.dialog({
                title: host.name + ' doesn\u2019t answer',
                body: 'Make sure that the PC is on and that Sunshine is running.',
                buttons: buttons
            });
        });
    }

    function pair(host) {
        if (host.currentGame) {
            ML.dialog({
                title: host.name + ' is busy',
                body: 'Pairing is not possible while a game is being streamed. Quit it on the PC first.',
                buttons: [{ label: 'OK' }]
            });
            return;
        }

        var random = new Uint32Array(1);
        crypto.getRandomValues(random);
        var pin = ('000' + random[0] % 10000).slice(-4);
        var cancelled = false;
        function cancel() { cancelled = true; }

        var body = ML.el('div');
        body.appendChild(ML.el('div', '', 'On the PC, open https://localhost:47990 in a browser and go to PIN. ' +
            'Select this TV if it asks for a device, then enter:'));
        body.appendChild(ML.el('b', 'pin', pin));
        body.appendChild(ML.el('div', '', 'The device name there can be anything. This closes by itself once it worked.'));
        var dialog = ML.dialog({
            title: 'Pair with ' + host.name,
            body: body,
            buttons: [{ label: 'Cancel', action: cancel }],
            back: cancel
        });

        host.pair(pin).then(function () {
            saveHosts();
            renderHosts();
            dialog.close();
            if (!cancelled) {
                ML.toast('Paired with ' + host.name);
                showApps(host);
            }
        }, function (error) {
            ML.log('Pairing failed', error);
            dialog.close();
            if (!cancelled) {
                ML.dialog({
                    title: 'Pairing didn\u2019t work',
                    body: 'The PIN was wrong, or it took too long.',
                    buttons: [{ label: 'Try again', action: function () { openPc(host); } }, { label: 'Cancel' }]
                });
            }
        });
    }

    // Apps ------------------------------------------------------------------------------------
    function scrollToApp(element) {
        // Moves the list instead of scrolling the viewport, which is a lot smoother on the TV
        var viewport = ML.$('app-viewport').clientHeight;
        var list = ML.$('app-list');
        var limit = Math.max(0, list.offsetHeight - viewport);
        var offset = Math.min(limit, Math.max(0, element.offsetTop - (viewport - element.offsetHeight) / 2));
        list.style.transform = 'translateY(' + -Math.round(offset) + 'px)';
    }

    function renderApps(host, apps, focusId) {
        var list = ML.$('app-list');
        var running = apps.filter(function (app) { return app.id === host.currentGame; })[0];
        var toFocus = null;
        ML.clear(list);
        list.style.transform = 'none';
        ML.$('apps-title').textContent = host.name;
        ML.$('apps-subtitle').textContent = running ? running.title + ' is running' :
            apps.length ? 'What do you want to play?' : 'This PC has no apps set up in Sunshine.';

        apps.forEach(function (app) {
            var tile = ML.el('button', 'app focusable');
            var art = tile.appendChild(ML.el('div', 'art'));
            art.appendChild(ML.el('span', '', app.title));
            tile.appendChild(ML.el('div', 'title', app.title));
            if (app === running) tile.appendChild(ML.el('div', 'badge', 'Running'));
            tile.addEventListener('click', function () { chooseApp(host, app, apps); });
            list.appendChild(tile);
            if (app.id === (focusId || host.currentGame)) toFocus = tile;

            host.boxArt(app.id).then(function (url) {
                var image = new Image();
                image.onload = function () {
                    ML.clear(art);
                    art.appendChild(image);
                };
                image.src = url;
            }, function () {});
        });
        ML.nav.focus(toFocus || list.firstChild);
    }

    function showApps(host, focusId) {
        openHost = host;
        host.refresh().then(function () {
            if (!host.paired) throw new Error('This PC no longer recognizes the TV. Pair it again.');
            return host.apps();
        }).then(function (apps) {
            if (openHost !== host) return;
            show('apps');
            renderApps(host, apps, focusId);
        }).catch(function (error) {
            if (openHost !== host) return;
            ML.log('Unable to list apps', error);
            showHosts();
            ML.toast(error && error.message || 'Unable to get the app list from ' + host.name, 6000);
        });
    }

    function play(host, app) {
        ML.stream.start(host, app, function (error) {
            showApps(host, app.id);
            if (error) ML.dialog({ title: 'The stream ended', body: error, buttons: [{ label: 'OK' }] });
        });
    }

    function quitThen(host, title, next) {
        ML.toast('Quitting ' + title);
        host.quit().then(next, function (error) {
            ML.dialog({
                title: 'Unable to quit ' + title,
                body: error && error.message || 'The PC didn\u2019t answer.',
                buttons: [{ label: 'OK' }]
            });
        });
    }

    function chooseApp(host, app, apps) {
        if (ML.stream.active() || host.opening) return;
        host.opening = true;
        host.refresh().then(function () {
            host.opening = false;
            if (!host.currentGame) {
                play(host, app);
                return;
            }
            var running = apps.filter(function (a) { return a.id === host.currentGame; })[0];
            var title = running ? running.title : 'another app';
            if (host.currentGame === app.id) {
                ML.dialog({
                    title: app.title + ' is running',
                    buttons: [
                        { label: 'Resume', action: function () { play(host, app); } },
                        { label: 'Quit', action: function () {
                            quitThen(host, title, function () { showApps(host, app.id); });
                        } },
                        { label: 'Cancel' }
                    ]
                });
            } else {
                ML.dialog({
                    title: 'Quit ' + title + '?',
                    body: 'It has to be closed before ' + app.title + ' can start. Unsaved progress will be lost.',
                    buttons: [
                        { label: 'Quit and start', action: function () {
                            quitThen(host, title, function () { play(host, app); });
                        } },
                        { label: 'Cancel' }
                    ]
                });
            }
        }, function () {
            host.opening = false;
            ML.toast(host.name + ' doesn\u2019t answer');
        });
    }

    // Start -----------------------------------------------------------------------------------
    function frame(now) {
        requestAnimationFrame(frame);
        if (ML.stream.active()) ML.stream.tick();
        if (!ML.stream.active() || ML.stream.menuOpen()) ML.nav.pollGamepads(now);
    }

    function fail(title, body) {
        ML.$('loading').classList.remove('active');
        ML.dialog({ title: title, body: body, buttons: [{ label: 'Close Moonlight', action: ML.tv.exit }] });
    }

    // The client's identity. Hosts remember it, so it has to stay the same across restarts.
    function loadIdentity() {
        var saved = ML.store.get('identity', null);
        if (saved && saved.cert && saved.privateKey) return Promise.resolve(saved);
        ML.$('loading-detail').textContent = 'First start: creating this TV\u2019s identity';
        return ML.native.call('makeCert').then(function (identity) {
            ML.store.set('identity', identity);
            return identity;
        });
    }

    ML.settings.load();
    ML.settings.build([{
        label: 'Forget all PCs',
        action: function () {
            ML.dialog({
                title: 'Forget all PCs?',
                body: 'They have to be paired again afterwards.',
                buttons: [{ label: 'Forget', action: function () {
                    hosts.slice().forEach(removeHost);
                } }, { label: 'Cancel' }]
            });
        }
    }]);
    ML.tv.registerKeys();
    ML.$('settings-about').textContent = ML.tv.about();
    ML.$('btn-add').addEventListener('click', showAddDialog);
    ML.$('btn-scan').addEventListener('click', scan);
    ML.$('btn-settings').addEventListener('click', function () {
        ML.settings.render();
        show('settings');
    });
    document.addEventListener('visibilitychange', function () {
        // The TV freezes hidden apps, which would leave the stream hanging on the PC
        if (document.hidden) ML.stream.stop(false);
    });

    ML.$('loading').classList.add('active');
    ML.$('loading-text').textContent = 'Starting Moonlight';
    requestAnimationFrame(frame);

    ML.native.load().then(loadIdentity).then(function (identity) {
        return ML.native.call('httpInit', [identity.cert, identity.privateKey, '0123456789ABCDEF']);
    }).then(function () {
        ML.$('loading').classList.remove('active');
        hosts = ML.store.get('hosts', []).map(function (saved) { return new ML.Host(saved); });
        showHosts();
        pollHosts();
        setInterval(pollHosts, POLL_INTERVAL);
        scan();
        if (ML.store.get('crashed', false)) {
            ML.store.set('crashed', false);
            ML.dialog({
                title: 'Moonlight had to restart',
                body: 'The streaming module stopped unexpectedly. If this keeps happening, try 720p or the Standard video path.',
                buttons: [{ label: 'OK' }]
            });
        }
    }).catch(function (error) {
        ML.log('Startup failed', error);
        fail('Moonlight can\u2019t start', 'The streaming module didn\u2019t load: ' + (error && error.message || error));
    });
})();
