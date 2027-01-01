(function () {
    'use strict';

    // Presets follow Samsung's published limits for 2017 UHD sets: H.264 up to 60 Mbps
    var RESOLUTIONS = [
        { value: '1280x720', label: '720p', mbps: { 30: 5, 60: 10 } },
        { value: '1600x900', label: '900p', mbps: { 30: 8, 60: 15 } },
        { value: '1920x1080', label: '1080p', mbps: { 30: 10, 60: 20 } },
        { value: '2560x1440', label: '1440p', mbps: { 30: 20, 60: 40 }, plane: true },
        { value: '3840x2160', label: '4K', mbps: { 30: 30, 60: 40 }, plane: true }
    ];

    var values = {
        resolution: '1920x1080',
        fps: 60,
        bitrate: 20,
        renderer: 'plane',
        codec: 'auto',
        directDefaulted: true,
        lowLatency: true,
        hostAudio: false,
        optimize: false,
        mouse: 'pointer',
        stats: false
    };

    function preset() {
        var resolution = RESOLUTIONS.filter(function (r) { return r.value === values.resolution; })[0];
        return resolution.mbps[values.fps];
    }

    // The page is composited at 1080p, so higher resolutions need the video plane
    function resolutions() {
        return RESOLUTIONS.filter(function (r) { return !r.plane || values.renderer === 'plane'; });
    }

    function sanitize() {
        // The "Fast" path of 1.1.0 can freeze the TV's browser, and Standard is as fast now
        if (values.renderer !== 'plane') values.renderer = 'gl';
        if (values.codec !== 'hevc' && values.codec !== 'h264') values.codec = 'auto';
        if (!resolutions().some(function (r) { return r.value === values.resolution; })) {
            values.resolution = '1920x1080';
        }
        if (values.fps !== 30 && values.fps !== 60) values.fps = 60;
        if (!(values.bitrate >= 2 && values.bitrate <= 60)) values.bitrate = preset();
    }

    function save() {
        sanitize();
        ML.store.set('settings', values);
    }

    var OFF_ON = [{ value: false, label: 'Off' }, { value: true, label: 'On' }];

    var ROWS = [
        { key: 'resolution', label: 'Resolution', options: resolutions, presetBitrate: true,
          help: 'The TV upscales to 4K by itself. 1440p and 4K streaming need the direct video path below.' },
        { key: 'fps', label: 'Frame rate', presetBitrate: true,
          options: [{ value: 30, label: '30 fps' }, { value: 60, label: '60 fps' }],
          help: 'This panel is 60 Hz.' },
        { key: 'bitrate', label: 'Bitrate',
          options: [2, 5, 8, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60].map(function (n) {
              return { value: n, label: n + ' Mbps' };
          }),
          help: 'Changing resolution or frame rate resets this to a sensible value. Lower it if the picture stutters, especially on Wi-Fi.' },
        { key: 'renderer', label: 'Video path', presetBitrate: true,
          options: [{ value: 'plane', label: 'Direct' }, { value: 'gl', label: 'Standard' }],
          help: 'Direct uses the TV\u2019s hardware video player for much lower CPU use and supports 1440p and 4K. Moonlight switches back to Standard if unavailable.' },
        { key: 'codec', label: 'Video codec',
          options: [{ value: 'auto', label: 'Auto' }, { value: 'hevc', label: 'HEVC (H.265)' }, { value: 'h264', label: 'H.264' }],
          help: 'Auto uses H.264 up to 1440p (lowest delay) and HEVC for 4K (required for 4K 60 fps on this TV).' },
        { key: 'lowLatency', label: 'Low-delay decoding', options: OFF_ON,
          help: 'Keeps the TV\u2019s decoder from holding frames back. Turns itself off if no picture appears.' },
        { key: 'hostAudio', label: 'Also play sound on the PC', options: OFF_ON, help: '' },
        { key: 'optimize', label: 'Let the PC adjust game settings', options: OFF_ON,
          help: 'Only has an effect with NVIDIA GameStream hosts.' },
        { key: 'mouse', label: 'USB mouse',
          options: [{ value: 'pointer', label: 'Desktop pointer' }, { value: 'locked', label: 'Captured, for games' }],
          help: 'Click into the picture to start using a mouse that is plugged into the TV.' },
        { key: 'stats', label: 'Show statistics while streaming', options: OFF_ON,
          help: 'Play/Pause on the remote toggles them during a stream.' }
    ];

    function optionsOf(row) {
        return typeof row.options === 'function' ? row.options() : row.options;
    }

    function labelOf(row) {
        var option = optionsOf(row).filter(function (o) { return o.value === values[row.key]; })[0];
        return option ? option.label : String(values[row.key]) + (row.key === 'bitrate' ? ' Mbps' : '');
    }

    function render() {
        ROWS.forEach(function (row) {
            row.valueElement.textContent = labelOf(row);
        });
    }

    function change(row, step) {
        var options = optionsOf(row);
        var index = -1;
        options.forEach(function (o, i) { if (o.value === values[row.key]) index = i; });
        index = Math.min(Math.max(index + step, 0), options.length - 1);
        if (options[index].value === values[row.key]) return;
        values[row.key] = options[index].value;
        sanitize();
        if (row.presetBitrate) values.bitrate = preset();
        save();
        render();
    }

    ML.settings = {
        values: values,
        save: save,

        load: function () {
            var saved = ML.store.get('settings', {});
            Object.keys(values).forEach(function (key) {
                if (typeof saved[key] === typeof values[key]) values[key] = saved[key];
            });
            if (!saved.directDefaulted) {
                values.renderer = 'plane';
                values.directDefaulted = true;
                save();
            }
            sanitize();
        },

        // Builds the screen. actions: extra buttons, [{ label, action }]
        build: function (actions) {
            var list = ML.$('settings-list');
            ROWS.forEach(function (row) {
                var element = ML.el('button', 'setting focusable');
                element.appendChild(ML.el('span', 'label', row.label));
                row.valueElement = element.appendChild(ML.el('span', 'value'));
                element.row = row;
                element.addEventListener('click', function () {
                    // Accept cycles through the values, for remotes and pointers alike
                    var options = optionsOf(row);
                    var last = options[options.length - 1].value === values[row.key];
                    change(row, last ? -options.length : 1);
                });
                list.appendChild(element);
            });
            actions.forEach(function (spec) {
                var element = ML.el('button', 'setting action focusable');
                element.appendChild(ML.el('span', 'label', spec.label));
                element.addEventListener('click', spec.action);
                list.appendChild(element);
            });
            render();
        },

        render: render,

        layer: {
            onFocus: function (element) {
                ML.$('settings-help').textContent = element.row ? element.row.help : '';
            },
            key: function (name) {
                var row = document.activeElement && document.activeElement.row;
                if (row && (name === 'left' || name === 'right')) {
                    change(row, name === 'left' ? -1 : 1);
                    return true;
                }
                return false;
            }
        }
    };
})();
