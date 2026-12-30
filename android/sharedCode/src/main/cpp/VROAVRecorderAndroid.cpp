//
//  VROAVRecorderAndroid.h
//  ViroRenderer
//
//  Copyright © 2017 Viro Media. All rights reserved.
//
//  Permission is hereby granted, free of charge, to any person obtaining
//  a copy of this software and associated documentation files (the
//  "Software"), to deal in the Software without restriction, including
//  without limitation the rights to use, copy, modify, merge, publish,
//  distribute, sublicense, and/or sell copies of the Software, and to
//  permit persons to whom the Software is furnished to do so, subject to
//  the following conditions:
//
//  The above copyright notice and this permission notice shall be included
//  in all copies or substantial portions of the Software.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
//  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
//  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
//  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
//  CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
//  TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
//  SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

#include <VRORenderTarget.h>
#include <VROPlatformUtil.h>
#include "VROAVRecorderAndroid.h"
#include "VRODriverOpenGL.h"
#include "VROImageShaderProgram.h"
#include "VROImagePostProcess.h"
#include "VRORecorderEglSurfaceDisplay.h"
#include "VRORenderToTextureDelegateAndroid.h"
#include "VROTexture.h"
#include "jni/MediaRecorder_JNI.h"

VROAVRecorderAndroid::VROAVRecorderAndroid(std::shared_ptr<MediaRecorder_JNI> jRecorder) {
    _recorderDisplay = nullptr;
    _w_mediaRecorderJNI = jRecorder;
    _isRecording = false;
    _scheduledScreenShot = false;
    _hasWatermark = false;
    _watermarkImageWidth = 0;
    _watermarkImageHeight = 0;
    _watermarkWidthFraction = 0;
    _watermarkBottomMarginFraction = 0;
}

VROAVRecorderAndroid::~VROAVRecorderAndroid() {
}

void VROAVRecorderAndroid::init(std::shared_ptr<VRODriver> driver) {
    std::vector<std::string> blitSamplers = { "source_texture" };
    std::vector<std::string> blitCode = {
            "uniform sampler2D source_texture;",
            "frag_color = texture(source_texture, v_texcoord);"
    };

    std::shared_ptr<VROShaderProgram> blitShader
            = VROImageShaderProgram::create(blitSamplers, blitCode, driver);
    _recordingPostProcess = driver->newImagePostProcess(blitShader);
}

std::shared_ptr<VROImagePostProcess> VROAVRecorderAndroid::getWatermarkPostProcess(std::shared_ptr<VRODriver> driver) {
    if (_watermarkPostProcess == nullptr) {
        std::vector<std::string> blitSamplers = { "source_texture" };
        std::vector<std::string> blitCode = {
                "uniform sampler2D source_texture;",
                "frag_color = texture(source_texture, v_texcoord);"
        };
        std::shared_ptr<VROShaderProgram> blitShader
                = VROImageShaderProgram::create(blitSamplers, blitCode, driver);
        _watermarkPostProcess = driver->newImagePostProcess(blitShader);
        // The watermark comes from an android.graphics.Bitmap whose rows run top-to-bottom,
        // opposite GL's bottom-up texture convention; flip vertically so it isn't upside down.
        _watermarkPostProcess->setVerticalFlip(true);
    }
    return _watermarkPostProcess;
}

void VROAVRecorderAndroid::setWatermark(std::shared_ptr<VROTexture> texture, int imageWidth,
                                        int imageHeight, float widthFraction,
                                        float bottomMarginFraction) {
    _watermarkTexture = texture;
    _watermarkImageWidth = imageWidth;
    _watermarkImageHeight = imageHeight;
    _watermarkWidthFraction = widthFraction;
    _watermarkBottomMarginFraction = bottomMarginFraction;
    _hasWatermark = (texture != nullptr && imageWidth > 0 && imageHeight > 0);
}

void VROAVRecorderAndroid::clearWatermark() {
    _hasWatermark = false;
    _watermarkTexture = nullptr;
}

std::shared_ptr<VRORenderToTextureDelegateAndroid> VROAVRecorderAndroid::getRenderToTextureDelegate() {
    if (_renderToTextureDelegate == nullptr) {
        _renderToTextureDelegate = std::make_shared<VRORenderToTextureDelegateAndroid>(shared_from_this());
    }
    return _renderToTextureDelegate;
}

void VROAVRecorderAndroid::setEnableVideoFrameRecording(bool isRecording) {
    std::shared_ptr<MediaRecorder_JNI> jRecorder = _w_mediaRecorderJNI.lock();
    if (!jRecorder) {
        return;
    }

    _isRecording = isRecording;
    jRecorder->onEnableFrameRecording(isRecording);
}

void VROAVRecorderAndroid::scheduleScreenCapture() {
    _scheduledScreenShot = true;
}

bool VROAVRecorderAndroid::onRenderedFrameTexture(std::shared_ptr<VRORenderTarget> input,
                                                  std::shared_ptr<VRODriver> driver) {
    if (_isRecording) {
        if (_recorderDisplay == nullptr) {
            std::shared_ptr<VRODriverOpenGL> openGLDriver = std::static_pointer_cast<VRODriverOpenGL>(driver);
            _recorderDisplay = std::make_shared<VRORecorderEglSurfaceDisplay>(openGLDriver, shared_from_this());
        }
        _recorderDisplay->setViewport({0, 0, input->getWidth(), input->getHeight()});

        driver->bindRenderTarget(_recorderDisplay, VRORenderTargetUnbindOp::Invalidate);

        // In linear color mode (HDR enabled) the scene framebuffer holds linear RGB values;
        // gamma-encode them before the encoder reads the surface, otherwise recorded video
        // is noticeably darker than the live view. In non-linear mode the framebuffer is
        // already sRGB-encoded and can be blit straight through.
        // On a headset with passthrough, the room goes down first; the scene blends over it.
        drawPassthroughBackground(driver);

        if (driver->getColorRenderingMode() == VROColorRenderingMode::Linear) {
            getGammaPostProcess(driver)->blit({ input->getTexture(0) }, driver);
        } else {
            _recordingPostProcess->blit({ input->getTexture(0) }, driver);
        }

        // Composite the free-tier watermark on top of the just-blitted scene, into the
        // same recorder surface. We reduce the GL viewport to the watermark's rect and
        // blit the watermark texture through a passthrough shader; prepareForBlit()
        // (inside blit) enables alpha blending, so the watermark's alpha composites it
        // over the scene. The rect preserves the watermark's aspect ratio and is placed
        // bottom-center. GL's viewport origin is bottom-left, so the bottom margin maps
        // directly to the y offset. The watermark texture is vertically flipped (its
        // bitmap rows are top-to-bottom) via getWatermarkPostProcess()'s setVerticalFlip.
        if (_hasWatermark && _watermarkTexture && _watermarkImageWidth > 0) {
            int frameW = input->getWidth();
            int frameH = input->getHeight();

            int quadW = (int) (_watermarkWidthFraction * frameW);
            int quadH = (int) (quadW * ((float) _watermarkImageHeight / (float) _watermarkImageWidth));
            int quadX = (frameW - quadW) / 2;
            int quadY = (int) (_watermarkBottomMarginFraction * frameH);

            GL( glViewport(quadX, quadY, quadW, quadH) );
            getWatermarkPostProcess(driver)->blit({ _watermarkTexture }, driver);
            GL( glViewport(0, 0, frameW, frameH) );
        }
    }

    if (_scheduledScreenShot) {
        std::shared_ptr<MediaRecorder_JNI> jRecorder = _w_mediaRecorderJNI.lock();
        if (jRecorder) {
            // On Quest the bound target is OpenXR's, or the recorder's while a recording runs, so
            // this used to abort (and _pabort then crashed formatting the message). Both branches
            // below bind what they read from explicitly, so the read does not depend on it.
            if (driver->getRenderTarget() != input) {
                pinfo("Screenshot: bound render target is not the scene target; reading the scene target directly");
            }

            // The input target is LDR and has already been tone-mapped, but may need gamma correction.
            // We need gamma correction if we're in linear color space.
            if (driver->getColorRenderingMode() == VROColorRenderingMode::Linear) {
                std::shared_ptr<VRORenderTarget> ldrTarget = bindScreenshotLDRTarget(input->getWidth(), input->getHeight(), driver);
                getGammaPostProcess(driver)->blit({ input->getTexture(0) }, driver);
                ldrTarget->bindRead();
            }
            // Otherwise we can perform a direct read or blit
            else {
                input->bindRead();
            }

            // This will call glReadPixels up in Java, reading from the currently bound (READ) framebuffer
            jRecorder->onTakeScreenshot();
        }
        _scheduledScreenShot = false;
    }
    return true;
}

void VROAVRecorderAndroid::bindToEglSurface() {
    std::shared_ptr<MediaRecorder_JNI> jRecorder = _w_mediaRecorderJNI.lock();
    if (!jRecorder) {
        return;
    }

    jRecorder->onBindToEGLSurface();
}

void VROAVRecorderAndroid::unbindFromEGLSurface() {
    std::shared_ptr<MediaRecorder_JNI> jRecorder = _w_mediaRecorderJNI.lock();
    if (!jRecorder) {
        return;
    }

    jRecorder->onUnbindFromEGLSurface();
}

void VROAVRecorderAndroid::eglSwap() {
    std::shared_ptr<MediaRecorder_JNI> jRecorder = _w_mediaRecorderJNI.lock();
    if (!jRecorder) {
        return;
    }

    jRecorder->onEglSwap();
}

std::shared_ptr<VRORenderTarget> VROAVRecorderAndroid::bindScreenshotLDRTarget(int width, int height,
                                                                               std::shared_ptr<VRODriver> &driver) {
    if (!_screenshotLDRTarget) {
        pinfo("Creating screenshot LDR render target");
        _screenshotLDRTarget = driver->newRenderTarget( VRORenderTargetType::ColorTexture, 1, 1, false, false);
    }
    _screenshotLDRTarget->setViewport({0, 0, width, height});
    _screenshotLDRTarget->hydrate();

    driver->bindRenderTarget(_screenshotLDRTarget, VRORenderTargetUnbindOp::Invalidate);
    return _screenshotLDRTarget;
}

std::shared_ptr<VROImagePostProcess> VROAVRecorderAndroid::getGammaPostProcess(std::shared_ptr<VRODriver> driver) {
    if (!_gammaPostProcess) {
        // The sampler name in `samplers` must match the uniform name in the shader
        // code below — VROImagePostProcess uses `samplers` to locate and bind the
        // input texture(s) to the corresponding shader uniform(s). A name mismatch
        // leaves the sampler unbound and the shader reads from texture unit 0 with
        // no texture attached, producing a black frame.
        std::vector<std::string> samplers = { "hdr_texture" };
        std::vector<std::string> code = {
                "const highp float gamma = 2.2;",
                "uniform sampler2D hdr_texture;",
                "highp vec4 srgb_color = texture(hdr_texture, v_texcoord);",
                "highp vec3 gamma_color = pow(srgb_color.xyz, vec3(1.0 / gamma));",
                "frag_color = vec4(gamma_color, srgb_color.a);",
        };

        std::shared_ptr<VROShaderModifier> modifier = std::make_shared<VROShaderModifier>(VROShaderEntryPoint::Image, code);
        std::vector<std::shared_ptr<VROShaderModifier>> modifiers = { modifier };
        std::shared_ptr<VROImageShaderProgram> shader = std::make_shared<VROImageShaderProgram>(samplers, modifiers, driver);
        _gammaPostProcess = driver->newImagePostProcess(shader);
    }

    return _gammaPostProcess;
}
// ──────────────────────────────────────────────────────────────────────────────
// Passthrough background (headset recordings)
// ──────────────────────────────────────────────────────────────────────────────

void VROAVRecorderAndroid::setPassthroughBackground(const uint8_t *y, const uint8_t *uv,
                                                    int width, int height, const float H[9]) {
    std::lock_guard<std::mutex> lock(_backgroundMutex);
    if (!y || !uv || width <= 0 || height <= 0) {
        _hasBackground = false;
        return;
    }
    _backgroundY.assign(y, y + (size_t) width * height);
    _backgroundUV.assign(uv, uv + (size_t) (width / 2) * (height / 2) * 2);
    _backgroundWidth = width;
    _backgroundHeight = height;
    // The camera supplies rows. GLES only accepts column-major uniforms.
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            _backgroundH[col * 3 + row] = H[row * 3 + col];
        }
    }
    _backgroundFresh = true;
    _hasBackground = true;
}

namespace {
GLuint compileBackgroundShader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        pwarn("Passthrough background shader failed: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}
}  // namespace

void VROAVRecorderAndroid::drawPassthroughBackground(std::shared_ptr<VRODriver> driver) {
    std::lock_guard<std::mutex> lock(_backgroundMutex);
    if (!_hasBackground) {
        return;
    }
    if (_backgroundProgram == 0) {
        static const char *vs =
            "#version 300 es\n"
            "out vec2 v_ndc;\n"
            "void main() {\n"
            "  vec2 p = vec2(float((gl_VertexID & 1) * 2 - 1), float((gl_VertexID >> 1) * 2 - 1));\n"
            "  v_ndc = p;\n"
            "  gl_Position = vec4(p, 0.0, 1.0);\n"
            "}\n";
        static const char *fs =
            "#version 300 es\n"
            "precision highp float;\n"
            "in vec2 v_ndc;\n"
            "uniform mat3 u_H;\n"
            "uniform sampler2D u_y;\n"
            "uniform sampler2D u_uv;\n"
            "out vec4 o;\n"
            "void main() {\n"
            "  vec3 h = u_H * vec3(v_ndc, 1.0);\n"
            "  vec2 uv = h.xy / h.z;\n"
            "  if (h.z <= 0.0 || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {\n"
            "    o = vec4(0.0, 0.0, 0.0, 1.0);\n"
            "    return;\n"
            "  }\n"
            "  float y = texture(u_y, uv).r;\n"
            "  vec2 c = texture(u_uv, uv).rg - 0.5;\n"
            "  o = vec4(y + 1.402 * c.y, y - 0.344 * c.x - 0.714 * c.y, y + 1.772 * c.x, 1.0);\n"
            "}\n";
        GLuint v = compileBackgroundShader(GL_VERTEX_SHADER, vs);
        GLuint f = compileBackgroundShader(GL_FRAGMENT_SHADER, fs);
        if (!v || !f) {
            _hasBackground = false;   // do not try every frame
            return;
        }
        _backgroundProgram = glCreateProgram();
        glAttachShader(_backgroundProgram, v);
        glAttachShader(_backgroundProgram, f);
        glLinkProgram(_backgroundProgram);
        glDeleteShader(v);
        glDeleteShader(f);
        GLint linked = 0;
        glGetProgramiv(_backgroundProgram, GL_LINK_STATUS, &linked);
        if (!linked) {
            pwarn("Passthrough background program failed to link");
            glDeleteProgram(_backgroundProgram);
            _backgroundProgram = 0;
            _hasBackground = false;
            return;
        }
        glUseProgram(_backgroundProgram);
        glUniform1i(glGetUniformLocation(_backgroundProgram, "u_y"), 0);
        glUniform1i(glGetUniformLocation(_backgroundProgram, "u_uv"), 1);
        _backgroundHLoc = glGetUniformLocation(_backgroundProgram, "u_H");
        glGenTextures(1, &_backgroundYTex);
        glGenTextures(1, &_backgroundUVTex);
        for (GLuint t : {_backgroundYTex, _backgroundUVTex}) {
            glBindTexture(GL_TEXTURE_2D, t);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        _backgroundFresh = true;
    }

    // Through the driver, so its cached state stays true.
    driver->setBlendingMode(VROBlendMode::None);
    driver->setDepthReadingEnabled(false);
    driver->setDepthWritingEnabled(false);
    driver->setCullMode(VROCullMode::None);

    GLint vao = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glBindVertexArray(0);
    glUseProgram(_backgroundProgram);
    glUniformMatrix3fv(_backgroundHLoc, 1, GL_FALSE, _backgroundH);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, _backgroundYTex);
    if (_backgroundFresh) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, _backgroundWidth, _backgroundHeight, 0, GL_RED,
                     GL_UNSIGNED_BYTE, _backgroundY.data());
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, _backgroundUVTex);
    if (_backgroundFresh) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, _backgroundWidth / 2, _backgroundHeight / 2, 0, GL_RG,
                     GL_UNSIGNED_BYTE, _backgroundUV.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        _backgroundFresh = false;
    }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glBindVertexArray((GLuint) vao);
    glActiveTexture(GL_TEXTURE0);
    // Shader and texture bindings changed behind the driver's back.
    std::static_pointer_cast<VRODriverOpenGL>(driver)->invalidateGLStateCache();
}
