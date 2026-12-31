// Bridge to the Native Client module.
(function () {
    'use strict';

    var module = null;
    var pending = {};
    var nextId = 1;
    var listeners = {};

    function emit(name, value) {
        (listeners[name] || []).forEach(function (fn) { fn(value); });
    }

    function onMessage(event) {
        var data = event.data;
        if (typeof data === 'string') {
            // "name" or "name: value"
            var split = data.indexOf(': ');
            var name = split < 0 ? data : data.slice(0, split);
            var value = split < 0 ? '' : data.slice(split + 2);
            if (name !== 'stats') ML.log(data);
            emit(name, value);
        } else if (data && pending[data.callbackId]) {
            var callback = pending[data.callbackId];
            delete pending[data.callbackId];
            callback[data.type](data.ret);
        }
    }

    ML.native = {
        on: function (name, fn) {
            (listeners[name] = listeners[name] || []).push(fn);
        },

        // Fire and forget
        post: function (method, params) {
            if (module) module.postMessage({ callbackId: 0, method: method, params: params || [] });
        },

        // Resolves or rejects with the module's answer
        call: function (method, params) {
            return new Promise(function (resolve, reject) {
                var id = nextId++;
                pending[id] = { resolve: resolve, reject: reject };
                module.postMessage({ callbackId: id, method: method, params: params || [] });
            });
        },

        load: function () {
            return new Promise(function (resolve, reject) {
                var stage = ML.$('stage');
                stage.addEventListener('load', function () { resolve(); }, true);
                stage.addEventListener('message', onMessage, true);
                stage.addEventListener('error', function () { reject(module.lastError || 'load error'); }, true);
                stage.addEventListener('crash', function () {
                    ML.log('Native module exited', module.exitStatus, module.lastError);
                    emit('crash', String(module.lastError || module.exitStatus));
                }, true);

                module = document.createElement('embed');
                module.setAttribute('type', 'application/x-nacl');
                module.setAttribute('src', 'nacl/moonlight.nmf');
                module.setAttribute('width', 1920);
                module.setAttribute('height', 1080);
                stage.appendChild(module);
            });
        }
    };
})();
