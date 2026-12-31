// Focus handling for the TV remote, game controllers, keyboards and the pointer.
//
// There is a stack of layers (screen, dialog, stream menu). Only the top one gets input. Layers:
//   { root: element, back: fn, key: fn(name) -> true if handled }
(function () {
    'use strict';

    var layers = [];

    var KEYS = {
        37: 'left', 38: 'up', 39: 'right', 40: 'down', 13: 'accept',
        10009: 'back', 27: 'back',                  // Remote's Back, Esc
        10252: 'play', 415: 'play', 19: 'play',     // Play/Pause, Play, Pause
        403: 'red'
    };

    function top() {
        return layers[layers.length - 1];
    }

    function candidates() {
        var layer = top();
        return layer ? [].filter.call(layer.root.querySelectorAll('.focusable'), function (e) {
            return e.offsetWidth > 0;
        }) : [];
    }

    // The highlight is a class instead of :focus, which only matches while the browser considers the
    // window active. That isn't a given after the streaming module had the input focus.
    var marked = null;

    function mark(element) {
        if (marked) marked.classList.remove('focused');
        marked = element;
        if (marked) marked.classList.add('focused');
    }

    function focus(element) {
        if (!element) return;
        layers.forEach(function (layer) {
            if (!layer.root.contains(element)) return;
            layer.focused = element;
            if (layer.onFocus) layer.onFocus(element);
            // Layers below the top one only remember it for later
            if (layer === top()) {
                element.focus();
                mark(element);
            }
        });
    }

    // Picks the closest element in the given direction, preferring ones that are lined up
    function move(direction) {
        var from = document.activeElement;
        var all = candidates();
        if (all.indexOf(from) < 0) {
            focus(top().focused && all.indexOf(top().focused) >= 0 ? top().focused : all[0]);
            return;
        }

        var a = from.getBoundingClientRect();
        var vertical = direction === 'up' || direction === 'down';
        var sign = direction === 'right' || direction === 'down' ? 1 : -1;
        var best = null, bestScore = Infinity;

        all.forEach(function (element) {
            if (element === from) return;
            var b = element.getBoundingClientRect();
            var dx = (b.left + b.right - a.left - a.right) / 2;
            var dy = (b.top + b.bottom - a.top - a.bottom) / 2;
            var along = (vertical ? dy : dx) * sign;
            var across = Math.abs(vertical ? dx : dy);
            var overlaps = vertical ? b.left < a.right && b.right > a.left : b.top < a.bottom && b.bottom > a.top;
            if (along < 8 || (!vertical && !overlaps)) return;
            var score = along + across * (overlaps ? 0.2 : 2);
            if (score < bestScore) {
                bestScore = score;
                best = element;
            }
        });
        focus(best);
    }

    function handle(name) {
        var layer = top();
        if (!layer) return;
        if (layer.key && layer.key(name)) return;
        if (name === 'accept') {
            if (candidates().indexOf(document.activeElement) >= 0) document.activeElement.click();
        } else if (name === 'back') {
            if (layer.back) layer.back();
        } else if (name === 'up' || name === 'down' || name === 'left' || name === 'right') {
            move(name);
        }
    }

    // Remote and keyboard ---------------------------------------------------------------------
    var lastKeyTime = 0;

    document.addEventListener('keydown', function (e) {
        if (ML.nav.capture && ML.nav.capture(e, true)) {
            e.preventDefault();
            return;
        }
        var layer = top();
        if (layer && layer.digit && ((e.keyCode >= 48 && e.keyCode <= 57) || e.keyCode === 190 || e.keyCode === 8)) {
            layer.digit(e.keyCode === 190 ? '.' : e.keyCode === 8 ? 'delete' : String(e.keyCode - 48));
            e.preventDefault();
            return;
        }
        var name = KEYS[e.keyCode];
        if (name) {
            lastKeyTime = Date.now();
            e.preventDefault();
            handle(name);
        }
    });

    document.addEventListener('keyup', function (e) {
        if (ML.nav.capture && ML.nav.capture(e, false)) e.preventDefault();
    });

    document.addEventListener('mouseover', function (e) {
        var element = e.target;
        while (element && element.classList && !element.classList.contains('focusable')) element = element.parentNode;
        if (element && element.classList && candidates().indexOf(element) >= 0) focus(element);
    });

    // Game controllers ------------------------------------------------------------------------
    var PAD_BUTTONS = { 0: 'accept', 1: 'back', 12: 'up', 13: 'down', 14: 'left', 15: 'right' };
    var REPEATABLE = { up: true, down: true, left: true, right: true };
    var held = {};

    ML.nav = {
        // Set while streaming: gets raw key events first and returns true for the ones it used
        capture: null,

        push: function (layer) {
            if (top()) top().focused = document.activeElement;
            layers.push(layer);
            if (document.activeElement) document.activeElement.blur();
            mark(null);
            focus(layer.initial || candidates()[0]);
        },

        pop: function (layer) {
            var index = layers.indexOf(layer);
            if (index < 0) return;
            var wasTop = index === layers.length - 1;
            layers.splice(index, 1);
            if (wasTop && top()) {
                var all = candidates();
                focus(all.indexOf(top().focused) >= 0 ? top().focused : all[0]);
            }
        },

        // Replaces the bottom layer, which is the screen. Dialogs above it stay in charge.
        setScreen: function (layer) {
            layers[0] = layer;
            if (layer === top()) {
                if (document.activeElement) document.activeElement.blur();
                mark(null);
                focus(candidates()[0]);
            }
        },

        // Call after the contents of the current layer changed
        refresh: function () {
            if (candidates().indexOf(document.activeElement) < 0) {
                var all = candidates();
                focus(all.indexOf(top().focused) >= 0 ? top().focused : all[0]);
            }
        },

        focus: focus,
        depth: function () { return layers.length; },

        gamepads: function () {
            return [].filter.call(navigator.getGamepads ? navigator.getGamepads() : [], function (pad) {
                return pad && pad.connected !== false;
            });
        },

        pollGamepads: function (now) {
            var down = {};
            ML.nav.gamepads().forEach(function (pad) {
                Object.keys(PAD_BUTTONS).forEach(function (index) {
                    var button = pad.buttons[index];
                    if (button && button.pressed) down[PAD_BUTTONS[index]] = true;
                });
                if (pad.axes[0] < -0.6) down.left = true;
                if (pad.axes[0] > 0.6) down.right = true;
                if (pad.axes[1] < -0.6) down.up = true;
                if (pad.axes[1] > 0.6) down.down = true;
            });

            Object.keys(down).forEach(function (name) {
                var fire = false;
                if (!held[name]) {
                    held[name] = now + 450;
                    fire = true;
                } else if (REPEATABLE[name] && now >= held[name]) {
                    held[name] = now + 130;
                    fire = true;
                }
                // Some firmwares also turn controller buttons into remote keys. Don't act twice.
                if (fire && Date.now() - lastKeyTime > 100) handle(name);
            });
            Object.keys(held).forEach(function (name) {
                if (!down[name]) delete held[name];
            });
        }
    };

    // Dialogs ---------------------------------------------------------------------------------
    // options: { title, body (string or element), buttons: [{ label, action }], back: fn }
    // Returns { close: fn }. Buttons close the dialog before running their action.
    ML.dialog = function (options) {
        var root = ML.el('div', 'dialog');
        var box = ML.el('div', 'box');
        var layer = { root: root, digit: options.digit };

        function close() {
            if (!root.parentNode) return;
            root.parentNode.removeChild(root);
            ML.nav.pop(layer);
        }

        box.appendChild(ML.el('h2', '', options.title));
        var body = ML.el('div', 'body');
        if (typeof options.body === 'string') body.textContent = options.body;
        else if (options.body) body.appendChild(options.body);
        box.appendChild(body);

        var row = ML.el('div', 'buttons');
        options.buttons.forEach(function (spec) {
            var button = ML.el('button', 'focusable', spec.label);
            button.addEventListener('click', function () {
                if (spec.keepOpen) {
                    spec.action();
                    return;
                }
                close();
                if (spec.action) spec.action();
            });
            row.appendChild(button);
        });
        box.appendChild(row);
        root.appendChild(box);
        ML.$('dialogs').appendChild(root);

        layer.back = function () {
            close();
            if (options.back) options.back();
        };
        ML.nav.push(layer);
        return { close: close };
    };
})();
