#pragma once

#include <QObject>
#include <QPointer>
#include <QString>

class QWebEnginePage;
class QWebEngineView;

// PreloadBridge — replacement for the vendor's Electron `window.preloadApi`
// bridge, per qt-tz.md FR-7 / §6.5.
//
// The C++ side exposes slots that the JS stub wires into controller objects
// matching the vendor's actual Electron preload API surface (reverse-engineered
// from build/main/preload.js in the official snap). Each controller mirrors the
// names the vendor app expects, so vendor code paths never throw or hang.
//
// Sync methods (e.g. isMaximized, zoomFactor) use Q_PROPERTY so QWebChannel
// serves them synchronously; async actions use slots.
class PreloadBridge : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QString appVersion READ appVersion CONSTANT)
    Q_PROPERTY(QString assetVersion READ assetVersion CONSTANT)
    Q_PROPERTY(bool isMaximized READ isMaximized NOTIFY maximizedChanged)
    Q_PROPERTY(bool spellCheckEnabled READ isSpellCheckEnabled NOTIFY spellCheckEnabledChanged)
public:
    explicit PreloadBridge(QObject* parent = nullptr);

    void setVersions(QString appVer, QString assetVer);

    QString appVersion() const { return m_appVersion; }
    QString assetVersion() const { return m_assetVersion; }

    // Sync getter exposed as Q_PROPERTY for the vendor's windowController.isMaximized.
    bool isMaximized() const;

    // Spell check (native QtWebEngine). Exposed to the vendor's appController
    // SPELLCHECK_ENABLED / SPELLCHECK_IS_ENABLED bridge calls.
    bool isSpellCheckEnabled() const;

    // Injected by MainWindow on the main page (and popup pages) at startup.
    void installOn(QWebEnginePage* page);

    // --- Async slots (QWebChannel → JS Promise) ---
    // These are wired into controller objects matching the vendor's API:
    //   windowController: minimize, maximize, unmaximize, close
    //   zoomController:   zoomIn, zoomOut, zoomReset
    //   urlController:    openExternal
public slots:
    void windowMinimize();
    void windowMaximize();
    void windowUnmaximize();
    void windowClose();
    void zoomIn();
    void zoomOut();
    void zoomReset();
    double zoomFactor() const;
    // Default parameter: QMetaObject registers both openExternal() and
    // openExternal(QString). Needed because the vendor occasionally calls
    // it with no arguments, and QWebChannel requires an exact signature match.
    void openExternal(const QString& url = QString());
    void setSpellCheckEnabled(bool enabled);
signals:
    void minimizeRequested();
    void maximizeToggleRequested();
    void closeRequested();
    void externalOpenRequested(const QUrl& url);
    void maximizedChanged();
    void spellCheckEnabledChanged();

private:
    QString m_appVersion;
    QString m_assetVersion;
    QPointer<QWebEngineView> m_view;  // set by installOn()
};
