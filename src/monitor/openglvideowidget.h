/*
    SPDX-FileCopyrightText: 2023 Meltytech, LLC
    SPDX-License-Identifier: GPL-3.0-or-later
*/

#pragma once

#include "videowidget.h"

#include <QOffscreenSurface>
#include <QPointer>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>

class OpenGLVideoWidget : public VideoWidget, protected QOpenGLFunctions
{
    Q_OBJECT

public:
    explicit OpenGLVideoWidget(int id, QObject *parent = nullptr);
    virtual ~OpenGLVideoWidget();
    const QStringList getGPUInfo() override;

public Q_SLOTS:
    void initialize() override;
    void renderVideo() override;
    void onFrameDisplayed(const SharedFrame &frame) override;

private:
    void createShader();

    // One Y/U/V texture trio plus the state needed to reuse it across
    // frames: the ids are only meaningful together with the size,
    // interpolation and context they were created for, so they are
    // swapped as a unit in the threaded-upload path.
    struct TextureSet
    {
        GLuint texture[3]{0, 0, 0};
        QSize size;
        // QPointer, not a raw pointer: a destroyed context whose address
        // is reused by a new one must not make stale texture ids look valid.
        QPointer<QOpenGLContext> context;
        int interpolation{-1};
        // GLsync (as void*, resolved dynamically) signalling that the
        // threaded upload into this set has completed on the GPU.
        // Travels with the set through the render/display swap; the
        // display side waits on it server-side (glWaitSync) instead of
        // the upload thread blocking in glFinish every frame.
        void *uploadFence{nullptr};
    };
    bool uploadTextures(QOpenGLContext *context, const SharedFrame &frame, TextureSet &set, bool nearestNeighborInterpolation);

    QOffscreenSurface m_offscreenSurface;
    std::unique_ptr<QOpenGLShaderProgram> m_shader;
    GLint m_projectionLocation;
    GLint m_modelViewLocation;
    GLint m_vertexLocation;
    GLint m_texCoordLocation;
    GLint m_colorspaceLocation;
    GLint m_textureLocation[3];
    QOpenGLContext *m_quickContext;
    std::unique_ptr<QOpenGLContext> m_context;
    QOpenGLFramebufferObject *m_fbo{nullptr};
    TextureSet m_renderTextures;
    // Two display sets, ping-ponged per upload so glTexSubImage2D never
    // targets the textures the previous draw may still be sampling
    // (which can stall or force the driver to rename the storage).
    TextureSet m_displayTextures[2];
    int m_displayTextureIndex{0};
    bool m_isThreadedOpenGL;
    // Bumped per new frame in onFrameDisplayed(); renderVideo() (non-
    // threaded path) re-uploads only when it differs from the generation
    // already in the display textures. Guarded by m_mutex.
    uint64_t m_frameGeneration{0};
    uint64_t m_uploadedGeneration{0};
    int m_uploadedWidth{0};
    int m_uploadedHeight{0};
    bool m_uploadedNearestNeighbor{false};
    int m_renderWidth{0};
    int m_renderHeight{0};
    bool m_renderNearestNeighbor{false};
};
