#pragma once

#include <algorithm>
#include <cmath>

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

struct ViewTransform {
    static constexpr float kMinZoom = 1.0f;
    static constexpr float kMaxZoom = 16.0f;
    static constexpr float kZoomStepFactor = 1.15f;

    float zoom = 1.0f;
    float panX = 0.0f;
    float panY = 0.0f;

    void reset() {
        zoom = 1.0f;
        panX = 0.0f;
        panY = 0.0f;
    }

    bool isZoomed() const {
        return zoom > 1.001f;
    }

    static RectF computeFitRect(int texW, int texH, int viewW, int viewH) {
        if (texW <= 0 || texH <= 0 || viewW <= 0 || viewH <= 0) {
            return RectF{0.0f, 0.0f, static_cast<float>(viewW), static_cast<float>(viewH)};
        }

        float imgAspect = static_cast<float>(texW) / static_cast<float>(texH);
        float viewAspect = static_cast<float>(viewW) / static_cast<float>(viewH);

        RectF r{};
        if (viewAspect > imgAspect) {
            r.h = static_cast<float>(viewH);
            r.w = r.h * imgAspect;
            r.y = 0.0f;
            r.x = (static_cast<float>(viewW) - r.w) * 0.5f;
        } else {
            r.w = static_cast<float>(viewW);
            r.h = r.w / imgAspect;
            r.x = 0.0f;
            r.y = (static_cast<float>(viewH) - r.h) * 0.5f;
        }
        return r;
    }

    void clampPan(int texW, int texH, int viewW, int viewH) {
        if (zoom <= kMinZoom + 1e-4f) {
            zoom = kMinZoom;
            panX = 0.0f;
            panY = 0.0f;
            return;
        }

        RectF fit = computeFitRect(texW, texH, viewW, viewH);
        float dstW = fit.w * zoom;
        float dstH = fit.h * zoom;

        if (dstW <= static_cast<float>(viewW)) {
            panX = 0.0f;
        } else {
            float maxPanX = (dstW - static_cast<float>(viewW)) * 0.5f;
            panX = std::clamp(panX, -maxPanX, maxPanX);
        }

        if (dstH <= static_cast<float>(viewH)) {
            panY = 0.0f;
        } else {
            float maxPanY = (dstH - static_cast<float>(viewH)) * 0.5f;
            panY = std::clamp(panY, -maxPanY, maxPanY);
        }
    }

    RectF computeDisplayRect(int texW, int texH, int viewW, int viewH) {
        clampPan(texW, texH, viewW, viewH);
        RectF fit = computeFitRect(texW, texH, viewW, viewH);
        float dstW = fit.w * zoom;
        float dstH = fit.h * zoom;
        float dstX = (static_cast<float>(viewW) - dstW) * 0.5f + panX;
        float dstY = (static_cast<float>(viewH) - dstH) * 0.5f + panY;
        return RectF{dstX, dstY, dstW, dstH};
    }

    // Zooms smoothly by wheelDelta (positive = zoom in, negative = zoom out),
    // keeping the image point under (anchorX, anchorY) fixed on screen.
    bool zoomAt(float wheelDelta, float anchorX, float anchorY, int texW, int texH, int viewW, int viewH) {
        if (wheelDelta == 0.0f || texW <= 0 || texH <= 0 || viewW <= 0 || viewH <= 0) {
            return false;
        }

        float oldZoom = zoom;
        float newZoom = std::clamp(oldZoom * std::pow(kZoomStepFactor, wheelDelta), kMinZoom, kMaxZoom);
        if (std::fabs(newZoom - oldZoom) < 1e-5f) {
            return false;
        }

        RectF oldRect = computeDisplayRect(texW, texH, viewW, viewH);
        // Normalized image coordinates currently under the cursor
        float u = (oldRect.w > 0.0f) ? ((anchorX - oldRect.x) / oldRect.w) : 0.5f;
        float v = (oldRect.h > 0.0f) ? ((anchorY - oldRect.y) / oldRect.h) : 0.5f;

        RectF fit = computeFitRect(texW, texH, viewW, viewH);
        float newW = fit.w * newZoom;
        float newH = fit.h * newZoom;

        float newX = anchorX - u * newW;
        float newY = anchorY - v * newH;

        zoom = newZoom;
        panX = newX - (static_cast<float>(viewW) - newW) * 0.5f;
        panY = newY - (static_cast<float>(viewH) - newH) * 0.5f;
        clampPan(texW, texH, viewW, viewH);
        return true;
    }

    void panBy(float dx, float dy, int texW, int texH, int viewW, int viewH) {
        if (!isZoomed()) return;
        panX += dx;
        panY += dy;
        clampPan(texW, texH, viewW, viewH);
    }
};

