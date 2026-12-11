#include "viewer_app.h"

#include <imgui.h>
#include <osgGA/EventQueue>
#include <osgGA/GUIEventAdapter>

#include "imgui_host.h"

namespace viewer {

bool ViewerApp::pickAt(int px, int py, uint32_t* outEncoded, float* outDepth, bool commitSelection) {
    if (!pipeline || !scheduler) return false;
    // Near rides on the scene radius: a fixed 0.1 near burns 24-bit depth
    // precision on large models and the unprojected pivot would wobble.
    const float pickNear = std::max(radius * 0.02f, 0.01f);
    const float pickFar = std::max(radius * 20.0f, 100.0f);
    const viewer::mat4 pickViewM = viewer::lookAtRH(
        camera.eye(), camera.focus, viewer::vec3(0, 0, 1));
    const viewer::mat4 pickProjM = viewer::perspectiveZO(
        0.9f, static_cast<float>(width) / height, pickNear, pickFar);
    const viewer::mat4 vp = pickProjM * pickViewM;
    float pickVP[16], pickFrustum[24];
    viewer::flatten(vp, pickVP);
    viewer::buildFrustum(vp, pickFrustum);
    const viewer::vec3 eyePos = camera.eye();
    const float pickEye[3] = {eyePos.x, eyePos.y, eyePos.z};
    float pickNdcX = 0.0f, pickNdcY = 0.0f;
    viewer::cursorNdc(px, py, width, height, &pickNdcX, &pickNdcY);
    pipeline->renderPick(g, pickVP, pickFrustum, &eyePos.x,
                         scheduler->update(pickEye), &pickTarget,
                         pickNdcX, pickNdcY);
    const uint32_t encoded = pickTarget.read(g);
    const float depth = pickTarget.readDepth(g);
    if (outEncoded) *outEncoded = encoded;
    if (outDepth) *outDepth = depth;
    if (encoded == 0)
    {
        // Miss: keep the current orbit centre untouched. Reverting to a
        // remembered point desynced from pan/zoom and made the next drag
        // swing around a stale spot.
        return false;
    }
    if (commitSelection)
    {
        selectInstance(encoded - 1u, false);
        instancePicked.emit(selectedId);
    }
    viewer::vec3 hitWorld;
    if (viewer::unprojectPickPixel(depth, px, py, width, height,
                                   vp, &hitWorld))
    {
        camera.setPivot(hitWorld);
    }
    return true;
}

void ViewerApp::processEvents() {
    if (!events) return;
    // Pump the Win32 message queue explicitly. The custom render loop
    // never enters a GetMessage/PeekMessage pump (osgViewer::run() would,
    // but this viewer owns its frame loop), so without this the queue
    // backs up: WndProc never runs, ImGui/OSG never see mouse input and
    // Windows ghosts the window as "not responding" while the render
    // loop keeps spinning. Everything below - ImGui input state and the
    // OSG event conversion in the window proc - only executes because
    // DispatchMessageW drives it.
    if (viewer::pumpWin32Messages())
    {
        done = true;
        return;
    }
    events->frame(osg::Timer::instance()->time_s());
    osgGA::EventQueue::Events list;
    events->takeEvents(list);
    const bool hudWantsMouse = hudReady && ImGui::GetIO().WantCaptureMouse;
    for (const osg::ref_ptr<osgGA::Event>& event : list)
    {
        osgGA::GUIEventAdapter* ev = dynamic_cast<osgGA::GUIEventAdapter*>(event.get());
        if (!ev) continue;
        // Interactive-degradation marker: any deliberate input (drag,
        // click, wheel, key) counts. FRAME events are enqueued every
        // iteration and MOVE/RESIZE are not deliberate either - counting
        // them made "interacting" permanently true, pinning the streaming
        // budget at the interactive minimum and making huge models look
        // like they never load.
        const auto eventType = ev->getEventType();
        const bool deliberateInput =
            eventType == osgGA::GUIEventAdapter::PUSH ||
            eventType == osgGA::GUIEventAdapter::RELEASE ||
            eventType == osgGA::GUIEventAdapter::DRAG ||
            eventType == osgGA::GUIEventAdapter::SCROLL ||
            eventType == osgGA::GUIEventAdapter::DOUBLECLICK ||
            eventType == osgGA::GUIEventAdapter::KEYDOWN ||
            eventType == osgGA::GUIEventAdapter::KEYUP;
        if (deliberateInput)
            lastInputTime = std::chrono::steady_clock::now();
        switch (ev->getEventType())
        {
        case osgGA::GUIEventAdapter::PUSH:
            // A press over the HUD never starts a camera gesture: the
            // drag that leaves the panel would otherwise apply the whole
            // panel-crossing delta in one step.
            if (hudWantsMouse)
            {
                dragging = false;
                break;
            }
            dragging = true;
            dragButtonMask = ev->getButtonMask();
            pressAdditive =
                (ev->getModKeyMask() & osgGA::GUIEventAdapter::MODKEY_CTRL) != 0;
            boxSelecting = ((ev->getModKeyMask() & osgGA::GUIEventAdapter::MODKEY_SHIFT) != 0) &&
                (dragButtonMask & osgGA::GUIEventAdapter::LEFT_MOUSE_BUTTON);
            boxAdditive = pressAdditive;
            lastX = ev->getX(); lastY = ev->getY();
            pressX = ev->getX(); pressY = ev->getY();
            boxX0 = boxX1 = pressX; boxY0 = boxY1 = pressY;
            gestureMoved = false;
            pressEncoded = 0;
            // Pick at press time: the orbit centre becomes the point
            // under the cursor so the drag that follows revolves around
            // the pressed position. Selection is NOT committed here - a
            // drag must not change the highlight; only a completed click
            // does (RELEASE without movement). Shift+LMB is box-select.
            if (!boxSelecting && !hudWantsMouse &&
                (dragButtonMask & osgGA::GUIEventAdapter::LEFT_MOUSE_BUTTON) &&
                pipeline && scheduler)
            {
                const int px = static_cast<int>(pressX);
                const int py = static_cast<int>(pressY);
                pickAt(px, py, &pressEncoded, nullptr, /*commitSelection=*/false);
            }
            if (std::getenv("FVM_INPUT_DEBUG"))
                std::printf("[input-debug] PUSH mask=%u at (%.1f, %.1f) hud=%d "
                            "pressEncoded=%u pivot=(%.3f, %.3f, %.3f)\n",
                            dragButtonMask, pressX, pressY, hudWantsMouse ? 1 : 0,
                            pressEncoded,
                            camera.pivot.x, camera.pivot.y, camera.pivot.z);
            break;
        case osgGA::GUIEventAdapter::DRAG:
            if (dragging)
            {
                const float dx = ev->getX() - lastX;
                const float dy = ev->getY() - lastY;
                // Advance the anchor even while the cursor is over the
                // HUD, or re-entering the scene applies the accumulated
                // panel-crossing delta in one jump.
                lastX = ev->getX(); lastY = ev->getY();
                if (std::fabs(ev->getX() - pressX) +
                        std::fabs(ev->getY() - pressY) > 3.0f)
                    gestureMoved = true;
                if (boxSelecting)
                {
                    boxX1 = ev->getX();
                    boxY1 = ev->getY();
                }
                else if (!hudWantsMouse)
                {
                    // Middle-button drag pans (scene follows the cursor);
                    // orbit keeps its world-up turntable around the picked
                    // orbit centre (the look target rides along).
                    if (dragButtonMask & osgGA::GUIEventAdapter::MIDDLE_MOUSE_BUTTON)
                        camera.pan(dx * panSpeed, dy * panSpeed, static_cast<float>(height), 0.9f);
                    else
                        camera.orbit(dx, dy);
                    if (std::getenv("FVM_INPUT_DEBUG"))
                    {
                        const viewer::vec3 e = camera.eye();
                        std::printf("[input-debug] DRAG d=(%.1f, %.1f) yaw=%.6f "
                                    "pitch=%.6f dist=%.3f eye=(%.3f, %.3f, %.3f) "
                                    "pivot=(%.3f, %.3f, %.3f)\n",
                                    dx, dy, camera.yaw, camera.pitch,
                                    camera.distance, e.x, e.y, e.z,
                                    camera.pivot.x, camera.pivot.y, camera.pivot.z);
                    }
                }
            }
            break;
        case osgGA::GUIEventAdapter::RELEASE:
            // Shift+LMB drag: box-select by projected instance AABB center.
            if (boxSelecting && gestureMoved && pipeline && scheduler)
            {
                const float x0 = std::min(boxX0, boxX1), x1 = std::max(boxX0, boxX1);
                const float y0 = std::min(boxY0, boxY1), y1 = std::max(boxY0, boxY1);
                const glm::mat4 bv = viewer::lookAtRH(camera.eye(), camera.focus, glm::vec3(0,0,1));
                const float bn = std::max(radius * 0.02f, 0.01f);
                const float bf = std::max(radius * 20.0f, 100.0f);
                const glm::mat4 bp = viewer::perspectiveZO(0.9f, static_cast<float>(width) / std::max(1,height), bn, bf);
                const glm::mat4 bvp = bp * bv;
                if (selectionMask.size() != model.instanceCount()) selectionMask.assign(model.instanceCount(), 0);
                if (!boxAdditive && selectionCount > 0) { std::fill(selectionMask.begin(), selectionMask.end(), 0u); selectionCount = 0; }
                const auto* inst = model.instanceData();
                for (size_t i = 0; i < model.instanceCount(); ++i)
                {
                    if (inst[i].visible == 0u) continue;
                    const auto gv = model.geometry(inst[i].geometryId);
                    const glm::vec3 local(gv.min[0] + gv.extent[0] * 0.5f,
                                          gv.min[1] + gv.extent[1] * 0.5f,
                                          gv.min[2] + gv.extent[2] * 0.5f);
                    const glm::quat q(inst[i].q[3], inst[i].q[0], inst[i].q[1], inst[i].q[2]); // w,x,y,z
                    const glm::vec3 world = q * (local * inst[i].scale) + glm::vec3(inst[i].t[0],inst[i].t[1],inst[i].t[2]);
                    const glm::vec4 clip = bvp * glm::vec4(world, 1.0f);
                    if (clip.w <= 0.0f) continue;
                    const float sx = (clip.x / clip.w * 0.5f + 0.5f) * static_cast<float>(width);
                    // Event coordinates are top-left origin (the same
                    // convention cursorNdc/pick use), so NDC y flips:
                    // pixel = (0.5 - ndcY*0.5) * height. The old
                    // bottom-up formula box-selected a vertically
                    // mirrored rectangle.
                    const float sy = (0.5f - clip.y / clip.w * 0.5f) * static_cast<float>(height);
                    if (sx >= x0 && sx <= x1 && sy >= y0 && sy <= y1)
                    {
                        if (selectionMask[i] == 0u) { selectionMask[i] = 1u; ++selectionCount; selectedId = static_cast<uint32_t>(i); }
                    }
                }
                selectionChanged.emit();
                std::printf("[select] box (%d,%d)-(%d,%d) selected=%zu\n", (int)x0,(int)y0,(int)x1,(int)y1, selectionCount);
            }
            // A click (press+release at the same position) commits the
            // pick made at press time: selection highlight + properties.
            // The press already moved the orbit centre; a drag therefore
            // never changes the selection.
            else if (dragging && !hudWantsMouse && !gestureMoved &&
                (dragButtonMask & osgGA::GUIEventAdapter::LEFT_MOUSE_BUTTON))
            {
                if (pressEncoded != 0)
                {
                    selectInstance(pressEncoded - 1u, pressAdditive);
                    instancePicked.emit(selectedId);
                    std::printf("[pick] click (%d,%d) -> instance %u, orbit-centre "
                                "(%.2f, %.2f, %.2f) dist %.2f\n",
                                static_cast<int>(pressX), static_cast<int>(pressY),
                                selectedId,
                                camera.pivot.x, camera.pivot.y, camera.pivot.z,
                                camera.distance);
                }
            }
            dragging = false;
            dragButtonMask = 0;
            pressEncoded = 0;
            boxSelecting = false;
            break;
        case osgGA::GUIEventAdapter::RESIZE:
            // The OSG window already resized its GL surface. Our viewport
            // (glViewport every frame), camera aspect, pick projection and
            // offscreen render targets (keyed on width/height) follow.
            width = std::max(1, static_cast<int>(ev->getWindowWidth()));
            height = std::max(1, static_cast<int>(ev->getWindowHeight()));
            pickTarget.setViewportSize(width, height);
            break;
        case osgGA::GUIEventAdapter::SCROLL:
            if (!hudWantsMouse)
            {
                // Standard convention (same as fbx_viewer): wheel up =
                // zoom in, wheel down = zoom out. Zoom toward the cursor:
                // the point under the mouse stays put on screen and the
                // view direction does not change, so the image never jumps.
                const float baseFactor =
                    ev->getScrollingMotion() == osgGA::GUIEventAdapter::SCROLL_UP
                        ? 0.88f : 1.14f;
                // Distance-proportional zoom: near the target the step shrinks
                // (distance / scene radius), far away it stays the full notch.
                // Never slower than 2% of the notch so the wheel always works.
                const float proximity = std::clamp(
                    camera.distance / std::max(radius, 1e-3f), 0.02f, 1.0f);
                const float factor =
                    1.0f + (baseFactor - 1.0f) * proximity * zoomSpeed;
                float ndcX = 0.0f, ndcY = 0.0f;
                viewer::cursorNdc(static_cast<int>(ev->getX()),
                                  static_cast<int>(ev->getY()),
                                  width, height, &ndcX, &ndcY);
                camera.zoomAt(factor, ndcX, ndcY,
                              static_cast<float>(width) /
                                  static_cast<float>(height),
                              0.9f);
                camera.distance = std::max(camera.distance, minDistance);
            }
            break;
        case osgGA::GUIEventAdapter::KEYDOWN:
            if (hudReady && ImGui::GetIO().WantCaptureKeyboard) break;
            switch (ev->getKey())
            {
            case 'h': case 'H':
                if (pipeline && selectionCount > 0 &&
                    selectionMask.size() == model.instanceCount())
                {
                    for (uint32_t i = 0; i < model.instanceCount(); ++i)
                        if (selectionMask[i] != 0u)
                            instanceVisibilityChanged.emit(i, false);
                    std::printf("[input] hid %zu selected instance(s)\n",
                                selectionCount);
                }
                else if (selectedId != 0xffffffffu && pipeline)
                {
                    instanceVisibilityChanged.emit(selectedId, false);
                    std::printf("[input] hid instance %u\n", selectedId);
                }
                break;
            case 'i': case 'I':
                // Isolate = the cull pass drops everything outside the
                // selection. Highlight-only when off; the mask itself is
                // untouched, so toggling back restores the full scene.
                isolateMode = !isolateMode;
                selectionChanged.emit();
                std::printf("[input] isolate %s (%zu selected)\n",
                            isolateMode ? "on" : "off", selectionCount);
                break;
            case 'x': case 'X':
                if (!selectionMask.empty())
                    std::fill(selectionMask.begin(), selectionMask.end(), 0u);
                selectionCount = 0;
                selectedId = 0xffffffffu;
                selectionChanged.emit();
                std::printf("[input] selection cleared\n");
                break;
            case 'w': case 'W': keyForward = true; break;
            case 's': case 'S': keyBack = true; break;
            case 'a': case 'A': keyLeft = true; break;
            case 'd': case 'D': keyRight = true; break;
            case 'e': case 'E': keyUp = true; break;
            case 'c': case 'C': keyDown = true; break;
            case 'r': case 'R':
                if (pipeline)
                {
                    for (uint32_t i = 0; i < model.instanceCount(); ++i)
                        instanceVisibilityChanged.emit(i, true);
                    std::printf("[input] restored %zu instances\n", model.instanceCount());
                }
                break;
            case 'p': case 'P':
                if (selectedId != 0xffffffffu && properties)
                    printProperties(*properties, selectedId);
                break;
            case 'f': case 'F':
                camera.focus = modelCenter;
                camera.pivot = modelCenter;
                camera.distance = std::max(modelDefaultDistance, minDistance);
                std::printf("[input] refocused on model bounds center "
                            "(dist %.2f)\n", camera.distance);
                break;
            case osgGA::GUIEventAdapter::KEY_Escape:
                done = true;
                break;
            default:
                break;
            }
            break;
        case osgGA::GUIEventAdapter::KEYUP:
            // Free-fly movement is hold-to-move: release stops it.
            switch (ev->getKey())
            {
            case 'w': case 'W': keyForward = false; break;
            case 's': case 'S': keyBack = false; break;
            case 'a': case 'A': keyLeft = false; break;
            case 'd': case 'D': keyRight = false; break;
            case 'e': case 'E': keyUp = false; break;
            case 'c': case 'C': keyDown = false; break;
            default: break;
            }
            break;
        default:
            break;
        }
    }
}

} // namespace viewer
