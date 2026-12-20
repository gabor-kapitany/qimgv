#include "mpvwidget.h"
#include <stdexcept>
#include <QOpenGLFunctions>

static void wakeup(void *ctx) {
    QMetaObject::invokeMethod((MpvWidget*)ctx, "on_mpv_events", Qt::QueuedConnection);
}

static void *get_proc_address(void *ctx, const char *name) {
    Q_UNUSED(ctx);
    QOpenGLContext *glctx = QOpenGLContext::currentContext();
    if (!glctx)
        return nullptr;
    return reinterpret_cast<void *>(glctx->getProcAddress(QByteArray(name)));
}

MpvWidget::MpvWidget(QWidget *parent, Qt::WindowFlags f)
    : QOpenGLWidget(parent, f)
{
    mpv = mpv_create();
    if(!mpv)
        throw std::runtime_error("could not create mpv context");

    this->setAttribute(Qt::WA_TransparentForMouseEvents, true);

    //mpv_set_option_string(mpv, "terminal", "yes");
    //mpv_set_option_string(mpv, "msg-level", "all=v");
    mpv_set_option_string(mpv, "vo", "libmpv");

    if (mpv_initialize(mpv) < 0)
        throw std::runtime_error("could not initialize mpv context");

    // Request hw decoding, just for testing.
    mpv::qt::set_property(mpv, "hwdec", "auto");

    //mpv::qt::set_property(mpv, "video-unscaled", "downscale-big");

    // Loop video
    setRepeat(true);

    // When a video ends (no looping, e.g. slideshow), stay on its last frame
    // instead of closing it. Otherwise mpv goes idle and shuts down its video
    // and audio output, and opening the next video has to start them again,
    // which makes the last frame stay up noticeably longer than when
    // switching videos by hand.
    mpv::qt::set_property(mpv, "keep-open", "yes");

    // Unmute
    setMuted(false);

    // the widget's own framebuffer keeps its contents between repaints,
    // which is what lets us hold the previous picture
    setUpdateBehavior(QOpenGLWidget::PartialUpdate);
    holdTimeout.setSingleShot(true);
    holdTimeout.setInterval(1500);
    connect(&holdTimeout, &QTimer::timeout, this, &MpvWidget::releaseHeldFrame);

    mpv_observe_property(mpv, 0, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 0, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv, 0, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv, 0, "eof-reached", MPV_FORMAT_FLAG);
    mpv_set_wakeup_callback(mpv, wakeup, this);
}

MpvWidget::~MpvWidget() {
    makeCurrent();
    renderFbo.reset();
    if (mpv_gl)
        mpv_render_context_free(mpv_gl);
    mpv_terminate_destroy(mpv);
}

void MpvWidget::command(const QVariant& params) {
    mpv::qt::command(mpv, params);
}

void MpvWidget::setProperty(const QString& name, const QVariant& value) {
    mpv::qt::set_property(mpv, name, value);
}

QVariant MpvWidget::getProperty(const QString &name) const {
    return mpv::qt::get_property(mpv, name);
}

void MpvWidget::setOption(const QString& name, const QVariant& value) {
    mpv::qt::set_property(mpv, name, value);
}

void MpvWidget::initializeGL() {
    mpv_opengl_init_params gl_init_params{get_proc_address, nullptr};
    mpv_render_param params[]{
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init_params},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };

    if(mpv_render_context_create(&mpv_gl, mpv, params) < 0)
        throw std::runtime_error("failed to initialize mpv GL context");
    mpv_render_context_set_update_callback(mpv_gl, MpvWidget::on_update, reinterpret_cast<void *>(this));
}

void MpvWidget::paintGL() {
    QSize size(width(), height());
    if(size.isEmpty())
        return;
    // While a new file loads, mpv still has to render (it waits for it), but
    // the result (black, or a stale frame) goes to an offscreen buffer, so the
    // widget keeps showing the previous picture (PartialUpdate preserves it).
    uint64_t flags = mpv_render_context_update(mpv_gl);
    bool justReleased = false;
    if(waitingFirstFrame && loadRestarted && (flags & MPV_RENDER_UPDATE_FRAME)) {
        // first frame of the new file: show it
        waitingFirstFrame = false;
        holdFrame = false;
        holdTimeout.stop();
        justReleased = true;
    }
    GLuint target = defaultFramebufferObject();
    if(holdFrame) {
        if(!renderFbo || renderFbo->size() != size)
            renderFbo.reset(new QOpenGLFramebufferObject(size));
        target = renderFbo->handle();
    }
    mpv_opengl_fbo mpfbo{static_cast<int>(target), size.width(), size.height(), 0};
    int flip_y{1};

    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &mpfbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };
    // See render_gl.h on what OpenGL environment mpv expects, and
    // other API details.
    mpv_render_context_render(mpv_gl, params);
    if(holdFrame)
        context()->functions()->glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
    if(justReleased)
        QMetaObject::invokeMethod(this, "frameReady", Qt::QueuedConnection);
}

void MpvWidget::loadFile(const QString &file) {
    // hold only if there is a picture on screen to hold
    holdFrame = isVisible();
    waitingFirstFrame = true;
    loadRestarted = false;
    holdTimeout.start();
    command(QStringList() << "loadfile" << file);
}

void MpvWidget::releaseHeldFrame() {
    if(!waitingFirstFrame && !holdFrame)
        return;
    waitingFirstFrame = false;
    holdFrame = false;
    update();
    emit frameReady();
}

void MpvWidget::on_mpv_events() {
    // Process all events, until the event queue is empty.
    while (mpv) {
        mpv_event *event = mpv_wait_event(mpv, 0);
        if (event->event_id == MPV_EVENT_NONE) {
            break;
        }
        handle_mpv_event(event);
    }
}

void MpvWidget::handle_mpv_event(mpv_event *event) {
    switch (event->event_id) {
    case MPV_EVENT_PROPERTY_CHANGE: {
        mpv_event_property *prop = reinterpret_cast<mpv_event_property*>(event->data);
        if(strcmp(prop->name, "time-pos") == 0) {
            if (prop->format == MPV_FORMAT_DOUBLE) {
                double time = *reinterpret_cast<double*>(prop->data);
                emit positionChanged(static_cast<int>(time));
            }
        } else if(strcmp(prop->name, "duration") == 0) {
            if(prop->format == MPV_FORMAT_DOUBLE) {
                double time = *reinterpret_cast<double*>(prop->data);
                emit durationChanged(static_cast<int>(time));
            }
            // (with keep-open, the end of a video is reported by eof-reached,
            // and a file that fails to play by MPV_EVENT_END_FILE)
        } else if(strcmp(prop->name, "pause") == 0) {
            int mode = *reinterpret_cast<int*>(prop->data);
            emit videoPaused(mode == 1);
        } else if(strcmp(prop->name, "eof-reached") == 0) {
            // reached the end and holding the last frame (keep-open)
            if(prop->format == MPV_FORMAT_FLAG && *reinterpret_cast<int*>(prop->data))
                emit playbackFinished();
        }
        break;
    }
    case MPV_EVENT_PLAYBACK_RESTART:
        // the new file is playing; its first frame gets shown on the next
        // repaint that brings a new frame
        loadRestarted = true;
        break;
    case MPV_EVENT_END_FILE: {
        mpv_event_end_file *ef = reinterpret_cast<mpv_event_end_file*>(event->data);
        if(ef && ef->reason == MPV_END_FILE_REASON_ERROR) {
            releaseHeldFrame(); // the new file failed; don't wait for it
            emit playbackFinished(); // e.g. a slideshow moves on
        }
        break;
    }
    default: ;
        // Ignore uninteresting or unknown events.
    }
}

// Make Qt invoke mpv_render_context_render() to draw a new/updated video frame.
void MpvWidget::maybeUpdate() {
    // If the Qt window is not visible, Qt's update() will just skip rendering.
    // This confuses mpv's render API, and may lead to small occasional
    // freezes due to video rendering timing out.
    // Handle this by manually redrawing.
    // Note: Qt doesn't seem to provide a way to query whether update() will
    //       be skipped, and the following code still fails when e.g. switching
    //       to a different workspace with a reparenting window manager.
    if(window()->isMinimized()) {
        makeCurrent();
        paintGL();
        context()->swapBuffers(context()->surface());
        doneCurrent();
    } else {
        update();
    }
}

void MpvWidget::on_update(void *ctx) {
    QMetaObject::invokeMethod((MpvWidget*)ctx, "maybeUpdate");
}

void MpvWidget::setMuted(bool mode) {
    if(mode)
        mpv::qt::set_property(mpv, "mute", "yes");
    else
        mpv::qt::set_property(mpv, "mute", "no");
    // While muted, don't play the audio track at all: no audio decoding,
    // and no audio device to open for every video, so switching is quicker.
    // (Like the --aid option, this stays in effect for the following files.)
    mpv::qt::set_property(mpv, "aid", mode ? "no" : "auto");
}

bool MpvWidget::muted() {
    return mpv::qt::get_property_variant(mpv, "mute").toBool();
}

int MpvWidget::volume() {
    return mpv::qt::get_property_variant(mpv, "volume").toInt();
}

void MpvWidget::setVolume(int vol) {
    qBound(0, vol, 100);
    mpv::qt::set_property_variant(mpv, "volume", vol);
}

void MpvWidget::setRepeat(bool mode) {
    if(mode)
        mpv::qt::set_property(mpv, "loop-file", "inf");
    else
        mpv::qt::set_property(mpv, "loop-file", "no");
}
