// Everything here has to run on Chromium 47 (Tizen 3.0). That rules out async/await, default and
// rest parameters, destructuring, let/const outside of strict mode, padStart, fetch aborts, ...
window.ML = {};

(function () {
    'use strict';

    ML.$ = function (id) {
        return document.getElementById(id);
    };

    ML.el = function (tag, className, text) {
        var element = document.createElement(tag);
        if (className) element.className = className;
        if (text !== undefined) element.textContent = text;
        return element;
    };

    ML.toggle = function (element, className, on) {
        if (on) element.classList.add(className);
        else element.classList.remove(className);
    };

    ML.clear = function (element) {
        while (element.firstChild) element.removeChild(element.firstChild);
    };

    ML.log = function () {
        console.log.apply(console, ['[moonlight]'].concat([].slice.call(arguments)));
    };

    // localStorage survives app restarts and updates on the TV
    ML.store = {
        get: function (key, fallback) {
            try {
                var value = localStorage.getItem('ml.' + key);
                return value === null ? fallback : JSON.parse(value);
            } catch (e) {
                return fallback;
            }
        },
        set: function (key, value) {
            try {
                localStorage.setItem('ml.' + key, JSON.stringify(value));
            } catch (e) {
                ML.log('Unable to save', key, e);
            }
        }
    };

    ML.randomHex = function (bytes) {
        var values = new Uint8Array(bytes);
        crypto.getRandomValues(values);
        return [].map.call(values, function (b) {
            return ('0' + b.toString(16)).slice(-2);
        }).join('');
    };

    var toastTimer;
    ML.toast = function (text, ms) {
        var toast = ML.$('toast');
        toast.textContent = text;
        toast.classList.add('active');
        clearTimeout(toastTimer);
        toastTimer = setTimeout(function () {
            toast.classList.remove('active');
        }, ms || 4000);
    };
})();
