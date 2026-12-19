#pragma once

#include <QtCore/QMetaObject>
#include <QOpenGLWidget>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>

#include <mpv/client.h>
#include <mpv/render_gl.h>
#include "qthelper.hpp"

#include <QDebug>
#include <ctime>
#include <QSurfaceFormat>
#include <QTimer>
#include <memory>

class MpvWidget Q_DECL_FINAL: public QOpenGLWidget {
    Q_OBJECT
public:
    MpvWidget(QWidget *parent = nullptr, Qt::WindowFlags f = Qt::Widget);
    ~MpvWidget() override;

    void command(const QVariant& params);
    void setOption(const QString &name, const QVariant &value);
    void setProperty(const QString& name, const QVariant& value);
    QVariant getProperty(const QString& name) const;
    // Related to this:
    // https://github.com/gnome-mpv/gnome-mpv/issues/245
    // Let's hope this wont break more than it fixes
    int width() const {
        return static_cast<int>(QOpenGLWidget::width() * this->devicePixelRatioF());
    }
    int height() const {
        return static_cast<int>(QOpenGLWidget::height() * this->devicePixelRatioF());
    }
    // Like the "loadfile" command, but the current picture stays on screen
    // until the new file's first frame is ready (no black flash in between).
    void loadFile(const QString &file);
    void setMuted(bool mode);
    void setRepeat(bool mode);
    bool muted();
    int volume();
    void setVolume(int vol);

signals:
    void durationChanged(int value);
    void positionChanged(int value);
    void videoPaused(bool);
    void playbackFinished();
    // first frame of a file opened with loadFile() is on screen
    void frameReady();

protected:
    void initializeGL() override;
    void paintGL() override;

private slots:
    void on_mpv_events();
    void maybeUpdate();
    void releaseHeldFrame();

private:
    void handle_mpv_event(mpv_event *event);
    static void on_update(void *ctx);

    mpv_handle *mpv;
    mpv_render_context *mpv_gl = nullptr;

    // mpv renders into this; it is copied to the screen unless we are
    // holding the previous picture while the next file loads
    std::unique_ptr<QOpenGLFramebufferObject> renderFbo;
    bool holdFrame = false;   // keep showing the previous picture
    bool waitingFirstFrame = false; // frameReady() not sent yet for the current file
    bool loadRestarted = false; // mpv reported the new file is playing
    QTimer holdTimeout;       // never hold longer than this
};
