#include "PreloadBridge.h"
#include "SettingsPath.h"

#include <QDesktopServices>
#include <QFile>
#include <QWebChannel>
#include <QWebEnginePage>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineView>
#include <QSettings>
#include <QWebEngineProfile>

PreloadBridge::PreloadBridge(QObject* parent) : QObject(parent) {}

void PreloadBridge::setVersions(QString appVer, QString assetVer)
{
    m_appVersion = std::move(appVer);
    m_assetVersion = std::move(assetVer);
}

bool PreloadBridge::isMaximized() const
{
    return m_view ? m_view->isMaximized() : false;
}

void PreloadBridge::windowMinimize()   { emit minimizeRequested(); }
void PreloadBridge::windowMaximize()   { emit maximizeToggleRequested(); }
void PreloadBridge::windowUnmaximize() { emit maximizeToggleRequested(); }
void PreloadBridge::windowClose()      { emit closeRequested(); }

void PreloadBridge::zoomIn()
{
    if (auto* p = m_view ? m_view->page() : nullptr)
        p->setZoomFactor(qBound(0.25, p->zoomFactor() + 0.1, 5.0));
}
void PreloadBridge::zoomOut()
{
    if (auto* p = m_view ? m_view->page() : nullptr)
        p->setZoomFactor(qBound(0.25, p->zoomFactor() - 0.1, 5.0));
}
void PreloadBridge::zoomReset()
{
    if (auto* p = m_view ? m_view->page() : nullptr)
        p->setZoomFactor(1.0);
}
double PreloadBridge::zoomFactor() const
{
    if (auto* p = m_view ? m_view->page() : nullptr)
        return p->zoomFactor();
    return 1.0;
}

void PreloadBridge::openExternal(const QString& url)
{
    if (!url.isEmpty())
        emit externalOpenRequested(QUrl(url));
}

bool PreloadBridge::isSpellCheckEnabled() const
{
    if (auto* p = m_view ? m_view->page() : nullptr)
        if (auto* prof = p->profile())
            return prof->isSpellCheckEnabled();
    return false;
}

void PreloadBridge::setSpellCheckEnabled(bool enabled)
{
    if (auto* p = m_view ? m_view->page() : nullptr) {
        if (auto* prof = p->profile()) {
            // Persist the user's intent; effective state also needs a language.
            QSettings(settingsPath(), QSettings::IniFormat)
                    .setValue(QStringLiteral("SpellCheck/Enabled"), enabled);
            const bool effective = enabled && !prof->spellCheckLanguages().isEmpty();
            if (prof->isSpellCheckEnabled() != effective) {
                prof->setSpellCheckEnabled(effective);
                emit spellCheckEnabledChanged();
            }
        }
    }
}

void PreloadBridge::installOn(QWebEnginePage* page)
{
    m_view = qobject_cast<QWebEngineView*>(page->parent());

    if (m_view) {
        connect(this, &PreloadBridge::minimizeRequested, m_view, &QWidget::showMinimized);
        connect(this, &PreloadBridge::maximizeToggleRequested, m_view, [this] {
            if (m_view)
                m_view->setWindowState(m_view->windowState() ^ Qt::WindowMaximized);
        });
        connect(this, &PreloadBridge::closeRequested, m_view, &QWidget::close);
    }
    connect(this, &PreloadBridge::externalOpenRequested, this,
            [](const QUrl& u) { QDesktopServices::openUrl(u); });

    // 1) WebChannel with this object.
    auto* channel = new QWebChannel(page);
    channel->registerObject(QStringLiteral("preloadBridge"), this);
    page->setWebChannel(channel);

    // 2) Inject qwebchannel.js + stub + CSS at document creation, main world.
    QFile qc(QStringLiteral(":/qtwebchannel/qwebchannel.js"));
    QString qwebchannelJs;
    if (qc.open(QIODevice::ReadOnly))
        qwebchannelJs = QString::fromUtf8(qc.readAll());

    const QString stubJs = qwebchannelJs + QStringLiteral(R"JS(
;(function () {
    'use strict';

    // --- Electron process stub: makes the vendor code detect us as desktop ---
    // The vendor's getPlatform() (module 207011 in app.bundle.js) checks:
    //   1. typeof process !== "undefined" && process.platform → switch to OS
    //   2. navigator.userAgent.includes("Electron")             → desktop flag
    //   3. Otherwise → Platform.Web (triggers browser-only alerts)
    // We provide process.platform="linux" so step 1 resolves to Platform.Linux
    // without needing "Electron" in QtWebEngine's user agent.
    window.process = { platform: 'linux', argv: [] };

    // --- CSS: hide window-control buttons (Qt provides native decorations) ---
    var style = document.createElement('style');
    style.textContent = '.win-top-panel { display: none !important; }';
    document.addEventListener('DOMContentLoaded', function () {
        (document.head || document.documentElement).appendChild(style);
    });

    // --- Helper: async wrapper that returns a Promise ---
    function wrapAsync(fn) {
        return function () {
            return new Promise(function (resolve) {
                fn.apply(this, arguments);
                resolve(null);
            });
        };
    }

    // --- Helper: sync getter via QWebChannel property ---
    function wrapSync(getter) {
        return function () { return getter(); };
    }

    // --- File download bridge (FR-12) ---
    // The desktop provider saves files via preloadApi.saveFileDialogController
    // .saveFile({content, fileName, type, extension, ...}) — an Electron IPC
    // call that, in the real app, opens a native save dialog and writes the
    // bytes from the main process. Our shell has no main process, so the stock
    // stub (a no-op) silently dropped every download once commit fab66e5 made
    // getPlatform() resolve to Platform.Linux. Bridge it instead: turn the
    // content into a Blob and click a hidden <a download>, which QtWebEngine
    // surfaces as QWebEngineProfile::downloadRequested — handled in main.cpp
    // with a QFileDialog and the suggested name. Keeps platform=Linux (so the
    // offline "no sync" desktop alerts stay fixed) while making downloads work.
    function triggerFileDownload(e) {
        return new Promise(function (resolve) {
            try {
                var o = e || {};
                var c = o.content;
                var part;
                if (c == null) {
                    part = '';
                } else if (typeof c === 'string') {
                    part = c;
                } else if (c instanceof ArrayBuffer) {
                    part = c;
                } else if (ArrayBuffer.isView(c)) {          // Uint8Array, Buffer, DataView
                    part = c;
                } else if (c.buffer instanceof ArrayBuffer) {
                    part = c.buffer;
                } else if (typeof c.length === 'number') {   // array-like
                    part = new Uint8Array(c);
                } else {
                    part = String(c);
                }
                var fileName = o.fileName || 'download';
                if (o.extension && fileName.indexOf('.') < 0)
                    fileName += '.' + o.extension;
                var blob = new Blob([part], { type: o.type || 'application/octet-stream' });
                var url = URL.createObjectURL(blob);
                var a = document.createElement('a');
                a.href = url;
                a.download = fileName;
                var root = document.body || document.documentElement;
                root.appendChild(a);
                a.click();
                root.removeChild(a);
                setTimeout(function () { URL.revokeObjectURL(url); }, 10000);
            } catch (err) {
                console.error('preloadApi.saveFile failed:', err);
            }
            resolve(null);
        });
    }

    // --- Backup bridge (FR-12) ---
    // The desktop bundle delegates backups to the Electron main process
    // (backupController.GET_RAW_BACKUP IPC); that client-side code is
    // tree-shaken out of this bundle (no prepareBackupForUser/JSZip/saveAs),
    // so the stock stub silently dropped backups. Reach the running provider
    // instead and call its own DB dump — this.db.backup(), a worker RPC — then
    // save the JSON through the same saveFile bridge used for downloads.
    // Produces a complete, import-compatible personal backup (includes auth
    // tokens: it is the user's own file). Obfuscated-logs zip is a separate item.
    var __webpackRequire = null;   // captured once, then cached
    function getWebpackRequire() {
        if (__webpackRequire) return __webpackRequire;
        try {
            var arr = window.webpackChunksingularityapp;
            if (!arr || typeof arr.push !== 'function') return null;
            // Webpack 5 invokes the chunk's runtime fn (3rd element) with
            // __webpack_require__ only inside the "needs loading" branch — i.e.
            // when a chunkId is NOT already in the installed-chunks map. A
            // positive id far outside the real chunk-id range reliably trips
            // that branch and hands us __webpack_require__ with no side effects
            // (empty module map, no network fetch). 2147483647 (2^31-1) is
            // version-stable: webpack's deterministic chunkId strategy only ever
            // emits small non-negative ints (current build: 94..939), so this
            // value can never collide with a real chunk across vendor updates.
            // Result is cached, so this pushes at most once.
            arr.push([[2147483647], {}, function (r) { __webpackRequire = r; }]);
            return __webpackRequire;
        } catch (e) {
            console.error('singularity-shell: getWebpackRequire failed', e);
            return null;
        }
    }

    var __provider = null;        // data provider, resolved once then cached
    var __cloneSkip = null;       // CloneDbMode.skip, resolved alongside the provider
    function findProvider(wr) {
        if (__provider) return __provider;
        try {
            // The module cache is a closure-local of __webpack_require__ (not
            // exposed as a property), so reading exports means calling wr(id) —
            // which RUNS the factory for any module not yet required (side
            // effects: listeners, timers, workers; a thrown error can poison the
            // cache). Narrow first by cheap, side-effect-free source-text
            // inspection, then resolve only the handful of candidates.
            var modules = wr.m || {};
            for (var id in modules) {
                var src;
                try { src = String(modules[id]); } catch (e) { continue; }
                // Provider: 'saveRawBackup' (the backup menu's entry point) is
                // rare in factory source (3 candidates here); the provider is
                // the one exposing both saveFile (the IPC seam we bridge) and
                // db.backup (the worker RPC we call) — that pair is unique.
                if (!__provider && src.indexOf('saveRawBackup') >= 0) {
                    var exp;
                    try { exp = wr(id); } catch (e) { exp = null; }
                    var d = exp && (exp.default || exp);
                    if (d && typeof d.saveFile === 'function'
                            && d.db && typeof d.db.backup === 'function') {
                        __provider = d;
                    }
                }
                // CloneDbMode = {skip:0, clone:1, cloneIfFirstCopyToday:2}.
                // Resolve skip from its defining module rather than hardcoding,
                // so a vendor enum reorder can't silently change the dump mode.
                if (__cloneSkip === null && src.indexOf('CloneDbMode') >= 0) {
                    var exp2;
                    try { exp2 = wr(id); } catch (e) { exp2 = null; }
                    var cm = exp2 && (exp2.CloneDbMode || (exp2.default && exp2.default.CloneDbMode));
                    if (cm && typeof cm === 'object' && typeof cm.skip === 'number') {
                        __cloneSkip = cm.skip;
                    }
                }
                if (__provider && __cloneSkip !== null) break;
            }
        } catch (e) {
            console.error('singularity-shell: findProvider failed', e);
        }
        if (__cloneSkip === null) __cloneSkip = 0;   // vendor default (CloneDbMode.skip)
        return __provider;
    }

    function todayStamp() {
        var d = new Date();
        function p(n) { return (n < 10 ? '0' : '') + n; }
        return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate());
    }

    function downloadRawBackup() {
        return new Promise(function (resolve) {
            var wr = getWebpackRequire();
            if (!wr) { console.error('singularity-shell: webpack require unavailable'); return resolve(null); }
            var provider = findProvider(wr);
            if (!provider) { console.error('singularity-shell: provider not found'); return resolve(null); }
            // db.backup(includeFiles, mode); mode = CloneDbMode.skip (resolved in
            // findProvider) — dumps the DB without cloning file blobs/avatars.
            // The worker RPC returns {name, data} where data is an importable
            // {version, created, data:{…tables…}} object (verified), so the
            // fallback below never double-encodes a string.
            provider.db.backup(false, __cloneSkip).then(function (res) {
                var data = res && res.data ? res.data : res;
                provider.saveFile({
                    content: JSON.stringify(data),
                    type: 'application/json',
                    fileName: 'singularity_backup_' + todayStamp() + '.json',
                    extension: 'json',
                    extensionName: 'Singularity Backup'
                });
                resolve(null);
            }, function (e) {
                console.error('singularity-shell: raw backup failed', e);
                resolve(null);
            });
        });
    }

    // --- Default stubs for every controller ---
    // Each method is an async no-op returning Promise<null> unless overridden.
    function makeStubController(methods) {
        var c = {};
        methods.forEach(function (m) {
            c[m] = function () { return Promise.resolve(null); };
        });
        return c;
    }

    // --- ipcRenderer stub ---
    // Messages to the main process have no receiver, but keep the handlers
    // the vendor registers for the opposite direction: its renderer-side
    // controllers expose their entry points as
    // ipcRenderer.on("RENDERER_CONTROLLER_CALL:<controller>:<method>"), and
    // setContextMenuFlags() replays such a call. As in the vendor's preload,
    // on() returns an unsubscribe function.
    var ipcHandlers = Object.create(null);
    var ipcStub = {
        send: function () {},
        on: function (channel, handler) {
            (ipcHandlers[channel] || (ipcHandlers[channel] = [])).push(handler);
            return function () { ipcStub.off(channel, handler); };
        },
        off: function (channel, handler) {
            var handlers = ipcHandlers[channel];
            if (!handlers) return;
            var i = handlers.indexOf(handler);
            if (i >= 0) handlers.splice(i, 1);
        }
    };
    function callRenderer(channel, args) {
        (ipcHandlers[channel] || []).slice().forEach(function (handler) {
            handler.apply(null, [{}].concat(args));   // Electron passes an event object first
        });
    }

    // --- Context-menu session flags (menuController.SET_CONTEXT_MENU_FLAGS) ---
    // The vendor draws its context menus in the page and, before each one,
    // reports the flags of the pending `contextmenu` event to the main process
    // (a sync IPC there). On `preferEntity` the main process leaves the menu to
    // the page: it opens no menu of its own and answers through the renderer's
    // OPEN_PENDING_ENTITY_CONTEXT_MENU, which opens the pending entity menu.
    // Only some page paths have a fallback that opens it without an answer,
    // 300 ms later. The engine's built-in context menu plays the native one
    // here. The main process can also attach text-edit items to its answer;
    // the shell has none to offer, so the entity menu opens without them.
    var contextMenuEvent = null;
    var contextMenuCancel = null;   // the event's own preventDefault(), see isPlainField
    window.addEventListener('contextmenu', function (e) {
        contextMenuEvent = e;
        contextMenuCancel = e.preventDefault.bind(e);
        if (isPlainField(e.target))
            e.preventDefault = function () {};
    }, true);

    // A text field without spell checking is the one target whose menu the
    // vendor's desktop build takes away only to replace it: it cancels the
    // `contextmenu` event and asks the main process for a native popup
    // (POPUP_MENU), where its web build leaves the menu to the browser. The
    // shell has no such popup, so that cancel is made a no-op and the engine's
    // menu stays. The test is the vendor's own (isNativeInput + spellcheck).
    function isPlainField(target) {
        return target instanceof Element
            && (target.tagName === 'INPUT' || target.tagName === 'TEXTAREA'
                || target.isContentEditable || target.contentEditable === 'true')
            && !target.spellcheck;
    }

    var contextMenuCallId = 0;
    function setContextMenuFlags(flags) {
        if (!(flags && flags.preferEntity)) return;   // no entity menu to open
        var event = contextMenuEvent;
        if (!event || event.eventPhase === Event.NONE) return;   // no `contextmenu` event in flight
        contextMenuCancel();
        var requestId = flags.requestId;
        setTimeout(function () {   // once the page has queued the menu
            callRenderer('RENDERER_CONTROLLER_CALL:menuController:OPEN_PENDING_ENTITY_CONTEXT_MENU',
                         [++contextMenuCallId, requestId]);
        }, 0);
    }

    // --- Remaining controller stubs ---
    var stubs = {
        appController:            makeStubController(['QUIT_APP','RESTART_APP','WORKERS_LANGUAGE','SPELLCHECK_ENABLED','SPELLCHECK_IS_ENABLED']),
        fileController:           makeStubController(['open','clear']),
        deepLinkController:       makeStubController(['APP_OPEN_URL']),
        purchaseController:       makeStubController(['fetchTariffs','initStoreListeners','purchase','purchaseRestore','disposeStoreListeners']),
        updateController:         makeStubController(['applyUpdateAndRestart','checkUpdates']),
        badgeController:          makeStubController(['BADGE_COUNT_CHANGE']),
        diskSpaceCheckerController: makeStubController(['isLowSpace']),
        quickEntryController:     makeStubController(['QUICK_ENTRY_REGISTER']),
        popupController:          makeStubController(['isVisible','open','setBounds','sendResult','close','onPopupControllerReady','updatePosition','focus']),
        saveFileDialogController: { saveFile: function (e) { return triggerFileDownload(e); } },
        clipboardController:      makeStubController(['clear','readText','readHTML','write','broadcastCopyCut','setContextMenuIsQuill']),
        dndController:            makeStubController(['REMOVE_CHECKLIST_FROM_EDITOR','DRAG_START','DRAG_END']),
        fetchController:          { fetch: function (url, options) { return window.fetch(url, options).then(function (r) { return r.arrayBuffer().then(function (body) { return { body: body, status: r.status, statusText: r.statusText, headers: Array.from(r.headers.entries()) }; }); }); } },
        backupController:         {
            GET_RAW_BACKUP: function () { return downloadRawBackup(); },
            // Deferred (FR-12 follow-up): the obfuscated logs+backup zip needs
            // censureDb + a bundled zip lib, neither of which the desktop bundle
            // ships. Warn instead of failing silently so the gap is visible.
            GET_LOG_FILE_WITH_OBFUSCATED_BACKUP: function () {
                console.warn('singularity-shell: obfuscated-logs backup is not yet implemented in the desktop wrapper (raw personal backup works).');
                return Promise.resolve(null);
            }
        },
        importController:         makeStubController(['IMPORT_THINGS','IMPORT_OMNIFOCUS','IMPORT_TICKTICK','IMPORT_CSV','IMPORT_TODOIST','IMPORT_EVERNOTE','IMPORT_NOTION']),
        menuController:           Object.assign(
            makeStubController(['TOOLBAR_UPDATED','SHOW_MAIN_MENU_AS_POPUP_MENU','POPUP_MENU',
                                'RUN_ENTITY_MENU_TEXT_ITEM','SET_LOCKED_MENU_ITEMS']),
            { SET_CONTEXT_MENU_FLAGS: setContextMenuFlags })
    };

    // --- windowController (defined first — bridge depends on it) ---
    var wcStub = {
        getId:         function () { return 1; },
        isVisible:     function () { return true; },
        isFocused:     function () { return true; },
        isMaximized:   function () { return false; },
        isFullScreen:  function () { return false; },
        minimize:          function () { return Promise.resolve(null); },
        maximize:          function () { return Promise.resolve(null); },
        unmaximize:        function () { return Promise.resolve(null); },
        close:             function () { return Promise.resolve(null); },
        hide:              function () { return Promise.resolve(null); },
        show:              function () { return Promise.resolve(null); },
        focus:             function () { return Promise.resolve(null); },
        blur:              function () { return Promise.resolve(null); },
        setAlwaysOnTop:    function () { return Promise.resolve(null); },
        moveTop:           function () { return Promise.resolve(null); },
        setFullScreen:     function () { return Promise.resolve(null); },
        OPEN_NEW_WINDOW:       function () { window.open('sg://renderer/index.html'); return Promise.resolve(null); },
        SET_ERROR_IN_RENDER:   function () { return Promise.resolve(null); },
        SHOW_POMODORO_SETTINGS: function () { return Promise.resolve(null); }
    };

    // Spreads wcStub methods so provider.window.focus() etc. work,
    // plus getPosition/getBounds/addListener from ipcRenderer.
    var winBridge = {
        getId:         wcStub.getId,
        isVisible:     wcStub.isVisible,
        isFocused:     wcStub.isFocused,
        isMaximized:   wcStub.isMaximized,
        isFullScreen:  wcStub.isFullScreen,
        minimize:      wcStub.minimize,
        maximize:      wcStub.maximize,
        unmaximize:    wcStub.unmaximize,
        close:         wcStub.close,
        hide:          wcStub.hide,
        show:          wcStub.show,
        focus:         wcStub.focus,
        blur:          wcStub.blur,
        setAlwaysOnTop: wcStub.setAlwaysOnTop,
        moveTop:       wcStub.moveTop,
        setFullScreen: wcStub.setFullScreen,
        OPEN_NEW_WINDOW:       wcStub.OPEN_NEW_WINDOW,
        SET_ERROR_IN_RENDER:   wcStub.SET_ERROR_IN_RENDER,
        SHOW_POMODORO_SETTINGS: wcStub.SHOW_POMODORO_SETTINGS,
        getPosition: function () { return [window.screenLeft, window.screenTop]; },
        getBounds:   function () { return { x: window.screenLeft, y: window.screenTop, width: window.innerWidth, height: window.innerHeight }; },
        addListener: function (ch, cb) { return ipcStub.on(ch, cb); },
        id: 1
    };

    // --- Assemble preloadApi ---
    window.preloadApi = {
        getPathForFile: function () { return undefined; },
        ipcRenderer:    ipcStub,
        isPopup:        false,
        renderer:       ipcStub,
        windowRenderToMainBridge: winBridge,
        windowController: wcStub,
        zoomController: {
            ZOOM_IN:   function () { return Promise.resolve(null); },
            ZOOM_OUT:  function () { return Promise.resolve(null); },
            ZOOM_RESET: function () { return Promise.resolve(null); }
        },
        urlController: {
            openExternal:     function (url) { window.open(url, '_blank'); return Promise.resolve(null); },
            openPath:         function () { return Promise.resolve(null); },
            supportsOpenPath: function () { return Promise.resolve(false); }
        }
    };

    // Merge remaining stubs
    Object.keys(stubs).forEach(function (k) { window.preloadApi[k] = stubs[k]; });

    // --- Wire QWebChannel → real implementations override the stubs ---
    if (typeof QWebChannel !== 'undefined' && typeof qt !== 'undefined'
            && qt.webChannelTransport) {
        new QWebChannel(qt.webChannelTransport, function (channel) {
            var b = channel.objects.preloadBridge;
            if (!b) return;

            // Window controller: async actions
            var wc = window.preloadApi.windowController;
            wc.minimize   = wrapAsync(function () { b.windowMinimize(); });
            wc.maximize   = wrapAsync(function () { b.windowMaximize(); });
            wc.unmaximize = wrapAsync(function () { b.windowUnmaximize(); });
            wc.close      = wrapAsync(function () { b.windowClose(); });
            wc.isMaximized = function () { return b.isMaximized; };

            // Zoom controller
            var zc = window.preloadApi.zoomController;
            zc.ZOOM_IN   = wrapAsync(function () { b.zoomIn(); });
            zc.ZOOM_OUT  = wrapAsync(function () { b.zoomOut(); });
            zc.ZOOM_RESET = wrapAsync(function () { b.zoomReset(); });

            // URL controller: real openExternal
            var uc = window.preloadApi.urlController;
            uc.openExternal = function (url) {
                // QWebChannel requires an explicit String() cast for argument
                // serialization; passing the raw value may produce an empty call.
                b.openExternal(String(url));
                return Promise.resolve(null);
            };
            // App controller: QUIT_APP → window.close()
            var ac = window.preloadApi.appController;
            ac.QUIT_APP = wrapAsync(function () { b.windowClose(); });
            // App controller: spell check toggle + query (native QtWebEngine).
            ac.SPELLCHECK_ENABLED = function (enabled) {
                var v = (enabled && typeof enabled === 'object')
                        ? enabled.enabled : enabled;
                b.setSpellCheckEnabled(!!v);
                return Promise.resolve(null);
            };
            ac.SPELLCHECK_IS_ENABLED = function () {
                return Promise.resolve(!!b.spellCheckEnabled);
            };

            // Shell info
            window.preloadApi.shellInfo = {
                appVersion:   b.appVersion,
                assetVersion: b.assetVersion
            };

        });
    }
})();
)JS");

    QWebEngineScript script;
    script.setName(QStringLiteral("preloadApi-stub"));
    script.setInjectionPoint(QWebEngineScript::DocumentCreation);
    script.setRunsOnSubFrames(true);
#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
    script.setWorldId(QWebEngineScript::MainWorld);
#endif
    script.setSourceCode(stubJs);
    page->scripts().insert(script);
}
