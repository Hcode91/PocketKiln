/*
 * PocketKiln: a stand-in for the Nintendo Web Framework (the "nwf" object Wii U HTML5 games are written against),
 * written from the calls those games make. Each page of the game (the GamePad page and the TV page, each in its
 * own frame of host.html) gets this script first; the state they share (controller, touch screen, motion, which
 * frame is which screen) lives on the host page, as window.top.__kiln.
 *
 * Also here: the WebKit-era browser calls the Wii U's browser still had (noteOn, createGainNode, ...).
 */
(function () {
    'use strict';
    var K = window.top.__kiln;
    if (!K) return;   // not inside the PocketKiln host page
    var self = window;

    // ------------------------------------------------------------------ old WebKit calls
    var AC = window.AudioContext || window.webkitAudioContext;
    if (AC) {
        window.AudioContext = window.webkitAudioContext = AC;
        var P = AC.prototype;
        if (!P.createGainNode) P.createGainNode = P.createGain;
        if (!P.createJavaScriptNode) P.createJavaScriptNode = P.createScriptProcessor;
        if (!P.createDelayNode) P.createDelayNode = P.createDelay;
        // the Wii U could send sound to the GamePad's or a Wii Remote's speaker: here it all comes out of the phone
        P.createOutputDeviceNode = function () { return this.createGain(); };
        var S = window.AudioBufferSourceNode && AudioBufferSourceNode.prototype;
        if (S) {
            if (!S.noteOn) S.noteOn = function (t) { try { this.start(t || 0); } catch (e) {} };
            if (!S.noteGrainOn) S.noteGrainOn = function (t, o, d) { try { this.start(t || 0, o, d); } catch (e) {} };
            if (!S.noteOff) S.noteOff = function (t) { try { this.stop(t || 0); } catch (e) {} };
        }
        var O = window.OscillatorNode && OscillatorNode.prototype;
        if (O) {
            if (!O.noteOn) O.noteOn = O.start;
            if (!O.noteOff) O.noteOff = O.stop;
        }
        // the microphone's sound only feeds the game's analyser (it used to play on the GamePad's speaker: on a phone
        // that would come straight back into the microphone)
        var A = window.AnalyserNode && AnalyserNode.prototype;
        if (A && !A.__kilnConnect) {
            A.__kilnConnect = A.connect;
            A.connect = function (dest) {
                if (this.__kilnMic) return dest;
                return A.__kilnConnect.apply(this, arguments);
            };
        }
    }
    if (!window.webkitRequestAnimationFrame) window.webkitRequestAnimationFrame = window.requestAnimationFrame.bind(window);
    if (!window.webkitCancelAnimationFrame) window.webkitCancelAnimationFrame = window.cancelAnimationFrame.bind(window);
    // the Wii U browser drew a camera picture straight from its stream
    CanvasRenderingContext2D.prototype.drawImageStream = function (stream, x, y, w, h) {
        if (stream && stream.readyState >= 2 && stream.videoWidth) {
            try { this.drawImage(stream, x, y, w, h); } catch (e) {}
        }
    };

    // Videos (and sounds) the game gives a src: the web view doesn't load media from the game's folder by itself
    // (it stays at "nothing loaded"), so the file is fetched like any other and played from memory
    var media = window.HTMLMediaElement && Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype, 'src');
    if (media && media.set && !HTMLMediaElement.prototype.__kilnSrc) {
        Object.defineProperty(HTMLMediaElement.prototype, '__kilnSrc', { value: true });
        Object.defineProperty(HTMLMediaElement.prototype, 'src', {
            configurable: true, enumerable: true,
            get: function () { return this.__kilnUrl || media.get.call(this); },
            set: function (v) {
                var u;
                try { u = new URL(String(v), location.href); } catch (e) { media.set.call(this, v); return; }
                if (u.origin !== location.origin) { media.set.call(this, v); return; }
                var el = this, url = u.href;
                el.__kilnUrl = url;
                fetch(url).then(function (r) {
                    if (!r.ok) throw new Error('HTTP ' + r.status);
                    return r.blob();
                }).then(function (blob) {
                    if (el.__kilnUrl !== url) return;   // given another src meanwhile
                    if (el.__kilnBlob) URL.revokeObjectURL(el.__kilnBlob);
                    el.__kilnBlob = URL.createObjectURL(blob);
                    media.set.call(el, el.__kilnBlob);
                }).catch(function (e) {
                    console.warn('PocketKiln: ' + url + ': ' + e);
                    if (el.__kilnUrl === url) media.set.call(el, url);
                });
            }
        });
    }

    // ------------------------------------------------------------------ events
    function Emitter() { this._l = {}; }
    Emitter.prototype.addEventListener = function (type, fn, ctx) {
        (this._l[type] = this._l[type] || []).push({ fn: fn, ctx: ctx });
    };
    Emitter.prototype.removeEventListener = function (type, fn) {
        var a = this._l[type]; if (!a) return;
        for (var i = a.length - 1; i >= 0; i--) if (a[i].fn === fn) a.splice(i, 1);
    };
    Emitter.prototype.removeAllEventListeners = function () { this._l = {}; };
    Emitter.prototype.hasEventListener = function (type) { return !!(this._l[type] && this._l[type].length); };
    Emitter.prototype.dispatchEvent = function (ev) {
        var a = (this._l[ev.type] || []).slice();
        ev.target = ev.target || this;
        for (var i = 0; i < a.length; i++) {
            try { a[i].fn.call(a[i].ctx || this, ev); } catch (e) { console.error(e); }
        }
    };
    function extend(o, proto) { Emitter.call(o); for (var k in Emitter.prototype) o[k] = Emitter.prototype[k]; return o; }

    var events = {
        ButtonControlEvent: { PRESS: 'buttonpress', RELEASE: 'buttonrelease', HOLD: 'buttonhold' },
        MovementControlEvent: { MOVE: 'movementmove' },
        TouchControlEvent: { UPDATE: 'touchupdate' },
        ControllerEvent: {
            CONNECTED: 'controllerconnected', DISCONNECTED: 'controllerdisconnected',
            EXTENSION_CONTROLLER_ADDED: 'extensionadded', EXTENSION_CONTROLLER_REMOVED: 'extensionremoved'
        },
        MicrophoneEvent: { READY: 'micready', OPEN: 'micopen', CLOSE: 'micclose', EXIT: 'micexit', ERROR: 'micerror' },
        CameraEvent: { READY: 'camready', OPEN: 'camopen', CLOSE: 'camclose', EXIT: 'camexit', ERROR: 'camerror' },
        SystemEvent: { HOME_BUTTON_PRESSED: 'homepressed', APPLICATION_RESUME: 'appresume' }
    };

    // ------------------------------------------------------------------ controllers
    // Button codes (the GamePad's are the console's own bit values); each controller type has its own set
    var GP = { A: 0x8000, B: 0x4000, X: 0x2000, Y: 0x1000, LEFT: 0x0800, RIGHT: 0x0400, UP: 0x0200, DOWN: 0x0100,
        ZL: 0x0080, ZR: 0x0040, L: 0x0020, R: 0x0010, PLUS: 0x0008, MINUS: 0x0004, HOME: 0x0002,
        R_STICK: 0x20000, L_STICK: 0x40000 };
    var ControllerButton = {};
    for (var g in GP) ControllerButton['GAMEPAD_' + g] = GP[g];
    var WR = ['LEFT', 'RIGHT', 'DOWN', 'UP', 'PLUS', '2', '1', 'B', 'A', 'MINUS', 'HOME', 'Z', 'C'];
    WR.forEach(function (n, i) { ControllerButton['WII_REMOTE_' + n] = 1 << i; ControllerButton['NUNCHUK_' + n] = 1 << i; });
    var CL = ['UP', 'LEFT', 'ZR', 'X', 'A', 'Y', 'B', 'ZL', 'R', 'PLUS', 'HOME', 'MINUS', 'L', 'DOWN', 'RIGHT'];
    CL.forEach(function (n, i) { ControllerButton['CLASSIC_' + n] = 1 << i; ControllerButton['PRO_' + n] = 1 << i; });
    ControllerButton.PRO_L_STICK = 1 << 17; ControllerButton.PRO_R_STICK = 1 << 16;

    function Stick(which) {
        extend(this);
        var w = which;
        Object.defineProperty(this, 'movementX', { get: function () { return K.pad[w + 'x']; } });
        Object.defineProperty(this, 'movementY', { get: function () { return K.pad[w + 'y']; } });
        K.sticks.push({ win: self, stick: this, which: w });
    }
    function TouchPanel() {
        extend(this);
        Object.defineProperty(this, 'touch', { get: function () { return K.touch.on ? 1 : 0; } });
        Object.defineProperty(this, 'screenX', { get: function () { return K.touch.x; } });
        Object.defineProperty(this, 'screenY', { get: function () { return K.touch.y; } });
        Object.defineProperty(this, 'x', { get: function () { return K.touch.x / 854; } });
        Object.defineProperty(this, 'y', { get: function () { return K.touch.y / 480; } });
    }
    function Gyro() {
        ['angleX', 'angleY', 'angleZ'].forEach(function (k) {
            Object.defineProperty(this, k, { get: function () { return K.motion[k]; } });
        }, this);
        ['x', 'y', 'z'].forEach(function (k) {
            Object.defineProperty(this, k, { get: function () { return K.motion['rate' + k.toUpperCase()]; } });
        }, this);
    }
    function Accel() {
        ['X', 'Y', 'Z'].forEach(function (k) {
            Object.defineProperty(this, 'acceleration' + k, { get: function () { return K.motion['acc' + k]; } });
            Object.defineProperty(this, k.toLowerCase(), { get: function () { return K.motion['acc' + k]; } });
        }, this);
    }

    var gamePad = null;
    function WiiUGamePad() {
        extend(this);
        this.name = 'gamepad';
        this.connected = true;
        this.buttons = extend({});
        this.leftStick = new Stick('l');
        this.rightStick = new Stick('r');
        this.touchPanel = new TouchPanel();
        this.gyroscope = new Gyro();
        this.accelerometer = new Accel();
        this.batteryLevel = 5;
        K.buttonTargets.push({ win: self, target: this.buttons });
    }
    WiiUGamePad.prototype.startVibrate = function (ms) { K.vibrate(ms || 200); };
    WiiUGamePad.prototype.stopVibrate = function () { K.vibrate(0); };
    WiiUGamePad.getController = function () { return gamePad || (gamePad = new WiiUGamePad()); };

    // the Wii Remote and the Pro Controller (a second player in co-op): none connected for now
    function Absent(name, id) {
        extend(this);
        this.name = name + id;
        this.connected = false;
        this.controllerId = id;
        this.buttons = extend({});
        this.leftStick = extend({ movementX: 0, movementY: 0 });
        this.rightStick = extend({ movementX: 0, movementY: 0 });
        this.extensionController = null;
    }
    Absent.prototype.startVibrate = function () {};
    Absent.prototype.stopVibrate = function () {};
    function absentType(name) {
        var made = {};
        var T = function (id) { Absent.call(this, name, id); };
        T.prototype = Object.create(Absent.prototype);
        T.getController = function (id) { id = id || 0; return made[id] || (made[id] = new T(id)); };
        return T;
    }
    var WiiRemote = absentType('wiiremote');
    WiiRemote.mouseEnabled = false;
    var WiiUProController = absentType('procontroller');
    function Nunchuk() {}
    function ClassicController() {}

    // ------------------------------------------------------------------ microphone (the GamePad's)
    function Microphone() { extend(this); this.isOpen = false; }
    Microphone.prototype.initialize = function () {
        var m = this;
        setTimeout(function () { m.dispatchEvent({ type: events.MicrophoneEvent.READY }); m.open(); }, 0);
    };
    Microphone.prototype.open = function () {
        var m = this;
        if (m.isOpen) return;
        K.micStream(function () {
            m.isOpen = true;
            m.dispatchEvent({ type: events.MicrophoneEvent.OPEN });
        });
    };
    Microphone.prototype.close = function () {
        this.isOpen = false;
        this.dispatchEvent({ type: events.MicrophoneEvent.CLOSE });
    };
    Microphone.prototype.exit = function () { this.close(); this.dispatchEvent({ type: events.MicrophoneEvent.EXIT }); };
    Microphone.prototype.registerState = function () {};
    // the sound the game listens to: the phone's microphone, plus a steady blow while the "Blow" button is held
    Microphone.prototype.createAudioSource = function (ctx) {
        var out = ctx.createGain();
        var plainConnect = out.connect;
        out.connect = function (dest) {
            if (dest && typeof dest === 'object') dest.__kilnMic = true;
            return plainConnect.apply(out, arguments);
        };
        var stream = K.mic.stream;
        if (stream) {
            try { ctx.createMediaStreamSource(stream).connect(out); } catch (e) { console.warn('mic source', e); }
        }
        // the blow: loud noise, switched by the button
        var len = ctx.sampleRate;
        var buf = ctx.createBuffer(1, len, ctx.sampleRate);
        var d = buf.getChannelData(0);
        for (var i = 0; i < len; i++) d[i] = Math.random() * 2 - 1;
        var noise = ctx.createBufferSource();
        noise.buffer = buf; noise.loop = true;
        var gate = ctx.createGain();
        gate.gain.value = 0;
        noise.connect(gate); gate.connect(out);
        try { noise.start(0); } catch (e) {}
        K.blowGates.push({ win: self, gain: gate.gain });
        return out;
    };
    var microphone = null;
    Microphone.getMicrophone = function () { return microphone || (microphone = new Microphone()); };

    // ------------------------------------------------------------------ camera (the GamePad's, facing the player)
    function Camera() {
        extend(this);
        this.capabilities = { frameRates: [15, 30], resolutions: [{ width: 640, height: 480 }] };
        this.imageStream = null;
        this.isOpen = false;
    }
    Camera.prototype.initialize = function () {
        var c = this;
        setTimeout(function () { c.dispatchEvent({ type: events.CameraEvent.READY }); }, 0);
    };
    Camera.prototype.open = function () {
        var c = this;
        if (c.isOpen) return;
        var video = document.createElement('video');
        video.muted = true; video.playsInline = true; video.autoplay = true;
        video.setAttribute('playsinline', '');
        c.imageStream = video;
        K.cameraStream(function (stream) {
            if (stream) { video.srcObject = stream; video.play().catch(function () {}); }
            c.isOpen = true;
            c.dispatchEvent({ type: events.CameraEvent.OPEN });
        });
    };
    Camera.prototype.close = function () {
        this.isOpen = false;
        this.dispatchEvent({ type: events.CameraEvent.CLOSE });
    };
    Camera.prototype.exit = function () { this.close(); };
    var camera = null;
    Camera.getCamera = function () { return camera || (camera = new Camera()); };

    // ------------------------------------------------------------------ displays
    function Display(which) {
        extend(this);
        this.which = which;
        Object.defineProperty(this, 'window', { get: function () { return K.frameWindow(which); } });
        Object.defineProperty(this, 'width', { get: function () { return which === 'tv' ? 1280 : 854; } });
        Object.defineProperty(this, 'height', { get: function () { return which === 'tv' ? 720 : 480; } });
    }
    Display.prototype.load = function (url) { K.loadScreen(this.which, url, self.location.href); };
    Display.prototype.show = function () { K.showScreen(this.which, true); };
    Display.prototype.hide = function () { K.showScreen(this.which, false); };
    Display.prototype.isVisible = function () { return K.screenShown(this.which); };
    var tvDisplay = new Display('tv'), gpDisplay = new Display('gp');
    var displayManager = {
        getTVDisplay: function () { return tvDisplay; },
        getGamePadDisplay: function () { return gpDisplay; },
        getInstance: function () { return displayManager; }
    };

    // ------------------------------------------------------------------ system
    var system = extend({
        homeButtonEnabled: true,
        screenCaptureEnabled: true,
        miiverseEnabled: false,
        languageCode: K.languageCode,
        regionCode: 2,
        version: '4.1.0'
    });
    var wiiuSystem = { getInstance: function () { return system; } };
    var memory = {
        getMemoryStats: function () { return { allocated: 0, free: 256 * 1024 * 1024, total: 256 * 1024 * 1024 }; },
        getMemoryAllocSizes: function () { return {}; },
        requestGC: function () {}
    };

    window.nwf = {
        events: events,
        input: {
            ControllerButton: ControllerButton,
            WiiUGamePad: WiiUGamePad,
            WiiRemote: WiiRemote,
            WiiUProController: WiiUProController,
            Nunchuk: Nunchuk,
            ClassicController: ClassicController,
            control: { TouchControl: { TOUCH_INVALID: 0, TOUCH_VALID: 1 } }
        },
        display: { DisplayManager: displayManager },
        system: { WiiUSystem: wiiuSystem, Memory: memory },
        media: { Microphone: Microphone, Camera: Camera }
    };

    // the GamePad page: touches on it are the GamePad's touch screen (in its own pixels, 854 x 480)
    if (K.frameName(self) === 'gp') {
        var touchId = null;
        var at = function (t) {
            K.touch.x = Math.max(0, Math.min(853, Math.round(t.clientX)));
            K.touch.y = Math.max(0, Math.min(479, Math.round(t.clientY)));
        };
        document.addEventListener('touchstart', function (e) {
            if (touchId === null && e.changedTouches.length) {
                var t = e.changedTouches[0];
                touchId = t.identifier; at(t); K.touch.on = true;
            }
            e.preventDefault();
        }, { passive: false });
        document.addEventListener('touchmove', function (e) {
            for (var i = 0; i < e.changedTouches.length; i++) if (e.changedTouches[i].identifier === touchId) at(e.changedTouches[i]);
            e.preventDefault();
        }, { passive: false });
        var end = function (e) {
            for (var i = 0; i < e.changedTouches.length; i++) if (e.changedTouches[i].identifier === touchId) { touchId = null; K.touch.on = false; }
        };
        document.addEventListener('touchend', end);
        document.addEventListener('touchcancel', end);
        // a mouse (testing on a computer) works too
        var down = false;
        document.addEventListener('mousedown', function (e) { down = true; at(e); K.touch.on = true; });
        document.addEventListener('mousemove', function (e) { if (down) at(e); });
        document.addEventListener('mouseup', function () { down = false; K.touch.on = false; });
    }
})();
