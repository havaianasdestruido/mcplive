/*
    SPDX-FileCopyrightText: 2023 Meltytech, LLC
    SPDX-License-Identifier: GPL-3.0-or-later
*/

#include "openglvideowidget.h"
#include "core.h"
#include "profiles/profilemodel.hpp"

#if QT_CONFIG(opengles2)
#include <QOpenGLFunctions_ES2>
#else
#include <QOpenGLFunctions_1_1>
#include <QOpenGLFunctions_3_2_Core>
#endif
#include <QOpenGLVersionFunctionsFactory>
#include <utility>

#ifdef QT_NO_DEBUG
#define check_error(fn)                                                                                                                                        \
    {                                                                                                                                                          \
    }
#else
#define check_error(fn)                                                                                                                                        \
    {                                                                                                                                                          \
        int err = fn->glGetError();                                                                                                                            \
        if (err != GL_NO_ERROR) {                                                                                                                              \
            qDebug() << "GL error" << Qt::hex << err << Qt::dec << "at" << __FILE__ << ":" << __LINE__;                                                        \
        }                                                                                                                                                      \
    }
#endif


namespace {
// glFenceSync/glWaitSync/glDeleteSync are GL 3.2 core / GLES 3.0 /
// ARB_sync, so they are not in QOpenGLFunctions (the ES2/desktop common
// subset). Resolve them once per context; nullptr means the driver has
// no sync objects and callers fall back to the old glFinish behaviour.
using GlFenceSyncFn = void *(*)(unsigned int, unsigned int);
using GlWaitSyncFn = void (*)(void *, unsigned int, unsigned long long);
using GlDeleteSyncFn = void (*)(void *);
struct SyncFns
{
    GlFenceSyncFn fenceSync{nullptr};
    GlWaitSyncFn waitSync{nullptr};
    GlDeleteSyncFn deleteSync{nullptr};
    bool resolved{false};
};
SyncFns syncFnsFor(QOpenGLContext *context)
{
    // Only ever called with a current context, from the upload thread
    // and from the render thread; each keeps its own cache so no lock
    // is needed. The function pointers are per-driver, not per-context.
    thread_local SyncFns fns;
    if (!fns.resolved && context) {
        fns.fenceSync = reinterpret_cast<GlFenceSyncFn>(context->getProcAddress("glFenceSync"));
        fns.waitSync = reinterpret_cast<GlWaitSyncFn>(context->getProcAddress("glWaitSync"));
        fns.deleteSync = reinterpret_cast<GlDeleteSyncFn>(context->getProcAddress("glDeleteSync"));
        fns.resolved = fns.fenceSync && fns.waitSync && fns.deleteSync;
    }
    return fns;
}
} // namespace

OpenGLVideoWidget::OpenGLVideoWidget(int id, QObject *parent)
    : VideoWidget{id, parent}
    , m_quickContext(nullptr)
    , m_isThreadedOpenGL(false)
{
}

OpenGLVideoWidget::~OpenGLVideoWidget()
{
    qDebug() << "begin";
    if (m_context && (m_renderTextures.texture[0] || m_displayTextures[0].texture[0] || m_displayTextures[1].texture[0])) {
        m_context->makeCurrent(&m_offscreenSurface);
        const SyncFns sync = syncFnsFor(m_context.get());
        if (sync.resolved) {
            if (m_renderTextures.uploadFence) {
                sync.deleteSync(m_renderTextures.uploadFence);
            }
            for (auto &set : m_displayTextures) {
                if (set.uploadFence) {
                    sync.deleteSync(set.uploadFence);
                }
            }
        }
        if (m_renderTextures.texture[0]) {
            m_context->functions()->glDeleteTextures(3, m_renderTextures.texture);
        }
        for (auto &set : m_displayTextures) {
            if (set.texture[0]) {
                m_context->functions()->glDeleteTextures(3, set.texture);
            }
        }
        m_context->doneCurrent();
    }
}

void OpenGLVideoWidget::initialize()
{
    qDebug() << "begin";
    auto context = static_cast<QOpenGLContext *>(quickWindow()->rendererInterface()->getResource(quickWindow(), QSGRendererInterface::OpenGLContextResource));
    m_quickContext = context;
    if (!context) {
        qWarning() << "OpenGLVideoWidget: no OpenGL context resource, monitor not initialized";
        return;
    }

    if (!m_offscreenSurface.isValid()) {
        m_offscreenSurface.setFormat(context->format());
        m_offscreenSurface.create();
    }
    Q_ASSERT(m_offscreenSurface.isValid());

    initializeOpenGLFunctions();
    qDebug() << "OpenGL vendor" << QString::fromUtf8((const char *)glGetString(GL_VENDOR));
    qDebug() << "OpenGL renderer" << QString::fromUtf8((const char *)glGetString(GL_RENDERER));
    qDebug() << "OpenGL threaded?" << context->supportsThreadedOpenGL();
    qDebug() << "OpenGL ES?" << context->isOpenGLES();
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &m_maxTextureSize);
    qDebug() << "OpenGL maximum texture size =" << m_maxTextureSize;
    GLint dims[2];
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, &dims[0]);
    qDebug() << "OpenGL maximum viewport size =" << dims[0] << "x" << dims[1];

    createShader();
    // Context may have been recreated: force a fresh texture upload even
    // if the new context happens to reuse the old pointer value.
    m_uploadedGeneration = 0;

    qDebug() << "end";
    VideoWidget::initialize();
}

void OpenGLVideoWidget::createShader()
{
    m_shader.reset(new QOpenGLShaderProgram);
    m_shader->addShaderFromSourceCode(QOpenGLShader::Vertex, "uniform highp mat4 projection;"
                                                             "uniform highp mat4 modelView;"
                                                             "attribute highp vec4 vertex;"
                                                             "attribute highp vec2 texCoord;"
                                                             "varying highp vec2 coordinates;"
                                                             "void main(void) {"
                                                             "  gl_Position = projection * modelView * vertex;"
                                                             "  coordinates = texCoord;"
                                                             "}");
    m_shader->addShaderFromSourceCode(QOpenGLShader::Fragment,
                                      "uniform sampler2D Ytex, Utex, Vtex;"
                                      "uniform lowp int colorspace;"
                                      "varying highp vec2 coordinates;"
                                      "void main(void) {"
                                      "  mediump vec3 texel;"
                                      "  texel.r = texture2D(Ytex, coordinates).r -  16.0/255.0;" // Y
                                      "  texel.g = texture2D(Utex, coordinates).r - 128.0/255.0;" // U
                                      "  texel.b = texture2D(Vtex, coordinates).r - 128.0/255.0;" // V
                                      "  mediump mat3 coefficients;"
                                      "  if (colorspace == 601 || colorspace == 170 || colorspace == 470) {"
                                      "    coefficients = mat3("
                                      "      1.1643,  1.1643,  1.1643," // column 1
                                      "      0.0,    -0.39173, 2.017,"  // column 2
                                      "      1.5958, -0.8129,  0.0);"   // column 3
                                      "  } else if (colorspace == 2020 || colorspace == 2021) {" // ITU-R BT.2020
                                      "    coefficients = mat3("
                                      "      1.1643,  1.1643,  1.1643,"
                                      "      0.0,    -0.1873,  2.1418,"
                                      "      1.6787, -0.6504,  0.0);"
                                      "  } else if (colorspace == 240) {" // SMPTE ST240
                                      "    coefficients = mat3("
                                      "      1.1643,  1.1643,  1.1643,"
                                      "      0.0,    -0.258,   2.0787,"
                                      "      1.7941, -0.5426,  0.0);"
                                      "  } else {"                      // ITU-R 709
                                      "    coefficients = mat3("
                                      "      1.1643, 1.1643, 1.1643," // column 1
                                      "      0.0,   -0.213,  2.112,"  // column 2
                                      "      1.793, -0.533,  0.0);"   // column 3
                                      "  }"
                                      "  gl_FragColor = vec4(coefficients * texel, 1.0);"
                                      "}");
    if (!m_shader->link()) {
        qWarning() << "OpenGLVideoWidget: shader link failed:" << m_shader->log();
    }
    m_textureLocation[0] = m_shader->uniformLocation("Ytex");
    m_textureLocation[1] = m_shader->uniformLocation("Utex");
    m_textureLocation[2] = m_shader->uniformLocation("Vtex");
    m_colorspaceLocation = m_shader->uniformLocation("colorspace");
    m_projectionLocation = m_shader->uniformLocation("projection");
    m_modelViewLocation = m_shader->uniformLocation("modelView");
    m_vertexLocation = m_shader->attributeLocation("vertex");
    m_texCoordLocation = m_shader->attributeLocation("texCoord");
}

bool OpenGLVideoWidget::uploadTextures(QOpenGLContext *context, const SharedFrame &frame, TextureSet &set, bool nearestNeighborInterpolation)
{
    const int width = frame.get_image_width();
    const int height = frame.get_image_height();
    const uint8_t *image = frame.get_image(mlt_image_yuv420p);
    if (!image || width <= 0 || height <= 0) {
        return false;
    }
    QOpenGLFunctions *f = context->functions();

    // Reuse the texture objects across frames instead of deleting and
    // recreating them on every repaint: recreating forces the driver to
    // allocate fresh texture storage (and orphan the old one, which may
    // still be sampled by the previous frame) 3x per frame. With a stable
    // size the planes are updated in place with glTexSubImage2D, which
    // uploads exactly the same texels in the same format, so the displayed
    // pixels are unchanged. Storage is (re)allocated only on the first
    // frame, on a size change, or when the context changes; in the last
    // case the old ids belong to the old context/share group and must not
    // be deleted here, where they could name unrelated textures.
    if (set.context != context || !set.texture[0]) {
        f->glGenTextures(3, set.texture);
        check_error(f);
        set.context = context;
        set.size = QSize();
        set.interpolation = -1;
    }
    const bool resize = set.size != QSize(width, height);
    const int interpolation = nearestNeighborInterpolation ? GL_NEAREST : GL_LINEAR;
    const bool setParameters = set.interpolation != interpolation;

    // The planes of pixel data may not be a multiple of the default 4 bytes.
    f->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // Upload each plane of YUV to a texture.
    const int planeWidth[3] = {width, width / 2, width / 2};
    const int planeHeight[3] = {height, height / 2, height / 2};
    const int64_t ySize = int64_t(width) * height;
    const int64_t cSize = int64_t(width / 2) * (height / 2);
    const uint8_t *planeData[3] = {image, image + ySize, image + ySize + cSize};
    for (int i = 0; i < 3; ++i) {
        f->glBindTexture(GL_TEXTURE_2D, set.texture[i]);
        check_error(f);
        if (setParameters) {
            f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, interpolation);
            f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, interpolation);
            f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            check_error(f);
        }
        if (resize) {
            f->glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, planeWidth[i], planeHeight[i], 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, planeData[i]);
        } else {
            f->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, planeWidth[i], planeHeight[i], GL_LUMINANCE, GL_UNSIGNED_BYTE, planeData[i]);
        }
        check_error(f);
    }
    set.size = QSize(width, height);
    set.interpolation = interpolation;
    // Restore the default pixel alignment .
    f->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    return true;
}

void OpenGLVideoWidget::renderVideo()
{
    auto context = static_cast<QOpenGLContext *>(quickWindow()->rendererInterface()->getResource(quickWindow(), QSGRendererInterface::OpenGLContextResource));
    if (!m_quickContext || !m_shader) {
        qDebug() << "No quickContext";
        return;
    }
    if (!context || !context->isValid()) {
        qDebug() << "No QSGRendererInterface::OpenGLContextResource";
        return;
    }
#ifndef QT_NO_DEBUG
    QOpenGLFunctions *f = context->functions();
#endif
    float width = this->width() * devicePixelRatioF();
    float height = this->height() * devicePixelRatioF();
    if (width <= 0 || height <= 0) {
        return;
    }

    if (!m_isThreadedOpenGL) {
        m_mutex.lock();
        if (!m_sharedFrame.is_valid()) {
            m_mutex.unlock();
            return;
        }
        // Repaints of an unchanged frame (pause, overlay animation, resize,
        // zoom) used to re-upload the whole YUV image every time. Only
        // upload when the frame, the interpolation mode or the GL context
        // actually changed; m_frameGeneration is bumped per new frame.
        const bool upToDate = m_displayTextures[m_displayTextureIndex].texture[0] && m_displayTextures[m_displayTextureIndex].context == context &&
                              m_uploadedGeneration == m_frameGeneration && m_uploadedNearestNeighbor == m_nearestNeighborInterpolation;
        if (!upToDate) {
            const int next = 1 - m_displayTextureIndex;
            if (uploadTextures(context, m_sharedFrame, m_displayTextures[next], m_nearestNeighborInterpolation)) {
                m_displayTextureIndex = next;
                m_uploadedGeneration = m_frameGeneration;
                m_uploadedNearestNeighbor = m_nearestNeighborInterpolation;
            }
        }
        m_mutex.unlock();
    }

    // Snapshot the display set under m_mutex: onFrameDisplayed() (GUI
    // thread) swaps m_displayTextures/m_displayTextureIndex under the same
    // mutex while renderVideo() runs on the scene-graph render thread.
    // Reading them unlocked here raced the swap (torn TextureSet/index).
    TextureSet displayTextures;
    {
        QMutexLocker locker(&m_mutex);
        displayTextures = m_displayTextures[m_displayTextureIndex];
        if (displayTextures.texture[0]) {
            // Take ownership of the upload fence: the snapshot waits on
            // and deletes it below, so the stored set must not keep a
            // dangling copy for the next frame / upload thread.
            m_displayTextures[m_displayTextureIndex].uploadFence = nullptr;
        }
    }
    if (!displayTextures.texture[0]) {
        return;
    }
    quickWindow()->beginExternalCommands();
    // Make the threaded upload visible to this context. glWaitSync is a
    // server-side wait: the GPU orders the draw after the upload without
    // stalling this (render) thread on the CPU, unlike the glFinish the
    // upload thread used to do per frame. (a03 rejected hunk, adapted to
    // the mutex snapshot above.)
    if (displayTextures.uploadFence) {
        const SyncFns sync = syncFnsFor(context);
        if (sync.resolved) {
            sync.waitSync(displayTextures.uploadFence, 0, 0xFFFFFFFFFFFFFFFFull); // GL_TIMEOUT_IGNORED
            sync.deleteSync(displayTextures.uploadFence);
        }
        displayTextures.uploadFence = nullptr;
    }
    // Only touch GL state once we know we will draw: setting it before the
    // early returns above left blend/depth disabled for the QML scene.
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glViewport(0, qRound(m_displayRulerHeight * devicePixelRatioF() * 0.5), int(width), int(height));
    check_error(f);
    // Bind textures.
    for (int i = 0; i < 3; ++i) {
        if (displayTextures.texture[i]) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, displayTextures.texture[i]);
            check_error(f);
        }
    }

    // Init shader program.
    m_shader->bind();
    m_shader->setUniformValue(m_textureLocation[0], 0);
    m_shader->setUniformValue(m_textureLocation[1], 1);
    m_shader->setUniformValue(m_textureLocation[2], 2);
    m_shader->setUniformValue(m_colorspaceLocation, pCore->getCurrentProfile()->colorspace());
    check_error(f);

    // Setup an orthographic projection.
    QMatrix4x4 projection;
    projection.scale(2.0f / width, 2.0f / height);
    m_shader->setUniformValue(m_projectionLocation, projection);
    check_error(f);

    // Set model view.
    QMatrix4x4 modelView;
    if (!m_monitorOffset.isNull()) {
        modelView.translate(m_monitorOffset.x() * devicePixelRatioF(), -m_monitorOffset.y() * devicePixelRatioF());
    }
    if (m_rect.width() > 0.0 && zoom() > 0.0) {
        if (offset().x() || offset().y()) modelView.translate(-offset().x() * devicePixelRatioF(), offset().y() * devicePixelRatioF());
        modelView.scale(zoom(), zoom());
    }
    m_shader->setUniformValue(m_modelViewLocation, modelView);
    check_error(f);

    // Provide vertices of triangle strip.
    width = m_rect.width() * devicePixelRatioF();
    height = m_rect.height() * devicePixelRatioF();
    // Stack arrays, not QVector heap allocs per frame (a03).
    const QVector2D vertices[4] = {QVector2D(-width / 2.0f, -height / 2.0f), QVector2D(-width / 2.0f, height / 2.0f),
                                   QVector2D(width / 2.0f, -height / 2.0f), QVector2D(width / 2.0f, height / 2.0f)};
    m_shader->enableAttributeArray(m_vertexLocation);
    check_error(f);
    m_shader->setAttributeArray(m_vertexLocation, vertices);
    check_error(f);

    // Provide texture coordinates.
    static const QVector2D texCoord[4] = {QVector2D(0.0f, 1.0f), QVector2D(0.0f, 0.0f), QVector2D(1.0f, 1.0f), QVector2D(1.0f, 0.0f)};
    m_shader->enableAttributeArray(m_texCoordLocation);
    check_error(f);
    m_shader->setAttributeArray(m_texCoordLocation, texCoord);
    check_error(f);

    // Render
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    check_error(f);

    if (m_sendFrame && m_analyseSem.tryAcquire(1)) {
        // Render RGB frame for analysis
        if (!qFuzzyCompare(m_zoom, 1.0f)) {
            // Disable monitor zoom to render frame
            modelView = QMatrix4x4();
            m_shader->setUniformValue(m_modelViewLocation, modelView);
        }
        if ((m_fbo == nullptr) || m_fbo->size() != m_profileSize) {
            delete m_fbo;
            QOpenGLFramebufferObjectFormat fmt;
            fmt.setSamples(1);
            m_fbo = new QOpenGLFramebufferObject(m_profileSize.width(), m_profileSize.height(), fmt); // GL_TEXTURE_2D);
        }
        m_fbo->bind();
        glViewport(0, 0, m_profileSize.width(), m_profileSize.height());

        QMatrix4x4 projection2;
        projection2.scale(2.0f / width, 2.0f / height);
        m_shader->setUniformValue(m_projectionLocation, projection2);

        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        check_error(f);
        m_fbo->release();
        Q_EMIT analyseFrame(m_fbo->toImage());
        m_sendFrame = false;
    }

    // Cleanup
    m_shader->disableAttributeArray(m_vertexLocation);
    m_shader->disableAttributeArray(m_texCoordLocation);
    m_shader->release();
    for (int i = 0; i < 3; ++i) {
        if (displayTextures.texture[i]) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, 0);
            check_error(f);
        }
    }
    glActiveTexture(GL_TEXTURE0);
    check_error(f);

    quickWindow()->endExternalCommands();
    VideoWidget::renderVideo();
}

void OpenGLVideoWidget::onFrameDisplayed(const SharedFrame &frame)
{
    {
        QMutexLocker locker(&m_mutex);
        ++m_frameGeneration;
    }
    if (m_isThreadedOpenGL && !m_context) {
        m_context.reset(new QOpenGLContext);
        if (m_context) {
            m_context->setFormat(m_quickContext->format());
            m_context->setShareContext(m_quickContext);
            m_context->create();
        }
    }
    if (m_context && m_context->isValid()) {
        // Using threaded OpenGL to upload textures.
        QOpenGLFunctions *f = m_context->functions();
        m_context->makeCurrent(&m_offscreenSurface);
        const SyncFns sync = syncFnsFor(m_context.get());
        if (sync.resolved && m_renderTextures.uploadFence) {
            // This set came back without being drawn (seek/scrub burst):
            // order the new upload behind its previous one, then drop
            // the fence. Display sets are not touched here -- the render
            // thread owns/takes their fences under m_mutex.
            sync.waitSync(m_renderTextures.uploadFence, 0, 0xFFFFFFFFFFFFFFFFull); // GL_TIMEOUT_IGNORED
            sync.deleteSync(m_renderTextures.uploadFence);
            m_renderTextures.uploadFence = nullptr;
        }
        uploadTextures(m_context.get(), frame, m_renderTextures, m_nearestNeighborInterpolation);
        f->glBindTexture(GL_TEXTURE_2D, 0);
        check_error(f);
        if (sync.resolved) {
            // a03: fence + flush instead of glFinish per frame. The
            // fence travels with the set through the swap below; the
            // display side glWaitSyncs it before binding. This was in
            // the a03 REPORT but missing from changes.patch on disk.
            m_renderTextures.uploadFence = sync.fenceSync(0x9117 /* GL_SYNC_GPU_COMMANDS_COMPLETE */, 0);
            f->glFlush();
        } else {
            f->glFinish();
        }
        m_context->doneCurrent();

        m_mutex.lock();
        std::swap(m_renderTextures, m_displayTextures[m_displayTextureIndex]);
        m_mutex.unlock();
    }
    VideoWidget::onFrameDisplayed(frame);
}

const QStringList OpenGLVideoWidget::getGPUInfo()
{
    // glGetString without a current context is undefined (null or crash
    // depending on the driver); this is called from the GUI thread.
    if (!m_isInitialized || !QOpenGLContext::currentContext()) {
        return {};
    }
    return {QString::fromUtf8((const char *)glGetString(GL_VENDOR)), QString::fromUtf8((const char *)glGetString(GL_RENDERER))};
}
