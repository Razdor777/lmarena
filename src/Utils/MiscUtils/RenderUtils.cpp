//
// Created by vastrakai on 7/7/2024.
//

#include "RenderUtils.hpp"

#include <SDK/Minecraft/ClientInstance.hpp>
#include <SDK/Minecraft/Rendering/GuiData.hpp>

#include "ColorUtils.hpp"
#include "MathUtils.hpp"

#include <cfloat>
#include <cmath>

void RenderUtils::drawOutlinedAABB(const AABB& aabb, bool filled, const ImColor& color)
{
    std::vector<ImVec2> imPoints = MathUtils::getImBoxPoints(aabb);

    auto drawList = ImGui::GetBackgroundDrawList();

    if (filled) drawList->AddConvexPolyFilled(imPoints.data(), imPoints.size(), ImColor(color.Value.x, color.Value.y, color.Value.z, 0.25f));
    drawList->AddPolyline(imPoints.data(), imPoints.size(), color, 0, 2.0f);
}

void RenderUtils::drawBox3D(const AABB& aabb, const ImColor& color, bool filled,
                            float thickness)
{
    auto* ci = ClientInstance::get();
    if (!ci) return;
    auto* guiData = ci->getGuiData();
    if (!guiData) return;

    const glm::vec3 mn = aabb.mMin;
    const glm::vec3 mx = aabb.mMax;

    // Порядок как у куба: 0..3 — низ (y = min), 4..7 — верх (y = max).
    const glm::vec3 corners[8] = {
        {mn.x, mn.y, mn.z}, {mx.x, mn.y, mn.z}, {mx.x, mn.y, mx.z}, {mn.x, mn.y, mx.z},
        {mn.x, mx.y, mn.z}, {mx.x, mx.y, mn.z}, {mx.x, mx.y, mx.z}, {mn.x, mx.y, mx.z},
    };

    auto corrected = transform.mMatrix;
    ImVec2 sp[8];
    bool   ok[8] = {false};
    for (int i = 0; i < 8; i++)
    {
        glm::vec2 screen{0.f, 0.f};
        // OWorldToScreen отдаёт false/FLT_MAX, когда точка за камерой: такую
        // вершину просто не рисуем, а не ломаем всю коробку.
        if (!corrected.OWorldToScreen(transform.mOrigin, corners[i], screen,
                                      transform.mFov, guiData->mResolution))
            continue;
        if (!std::isfinite(screen.x) || !std::isfinite(screen.y)) continue;
        if (screen.x == FLT_MAX || screen.y == FLT_MAX) continue;
        sp[i] = ImVec2(screen.x, screen.y);
        ok[i] = true;
    }

    auto drawList = ImGui::GetBackgroundDrawList();

    // Полупрозрачные грани: 6 квадов, каждый — если видны все 4 вершины.
    if (filled)
    {
        static const int faces[6][4] = {
            {0, 1, 2, 3}, // низ
            {4, 5, 6, 7}, // верх
            {0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7},
        };
        const ImColor faceColor(color.Value.x, color.Value.y, color.Value.z,
                                color.Value.w * 0.16f);
        for (const auto& f : faces)
        {
            if (!ok[f[0]] || !ok[f[1]] || !ok[f[2]] || !ok[f[3]]) continue;
            drawList->AddQuadFilled(sp[f[0]], sp[f[1]], sp[f[2]], sp[f[3]], faceColor);
        }
    }

    // 12 рёбер куба.
    static const int edges[12][2] = {
        {0, 1}, {1, 2}, {2, 3}, {3, 0}, // низ
        {4, 5}, {5, 6}, {6, 7}, {7, 4}, // верх
        {0, 4}, {1, 5}, {2, 6}, {3, 7}, // стойки
    };
    for (const auto& e : edges)
    {
        if (!ok[e[0]] || !ok[e[1]]) continue;
        drawList->AddLine(sp[e[0]], sp[e[1]], color, thickness);
    }
}

bool RenderUtils::worldToScreen(glm::vec3 pos, ImVec2& screenPos)
{
    // This is the single per-frame entry point of every visual module, and it
    // used to dereference both ClientInstance and GuiData raw. During a swap
    // chain resize (F11, dragging the window, minimise/restore) and while a
    // world is loading, GuiData is briefly gone — that is the crash that
    // happened when you resized the window. Returning false is safe: every
    // caller already treats a failed projection as "do not draw".
    auto* ci = ClientInstance::get();
    if (!ci) return false;

    auto* guiData = ci->getGuiData();
    if (!guiData) return false;

    auto corrected = transform.mMatrix;
    glm::vec2 screen;
    bool result = corrected.OWorldToScreen(transform.mOrigin, pos, screen, transform.mFov, guiData->mResolution);
    screenPos = ImVec2(screen.x, screen.y);
    return result;
}