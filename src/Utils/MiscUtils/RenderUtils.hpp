#pragma once
#include <Utils/Structs.hpp>
//
// Created by vastrakai on 7/7/2024.
//



class RenderUtils {
public:
    static inline FrameTransform transform;

    static void drawOutlinedAABB(const AABB& aabb, bool filled, const ImColor& color = ImColor(255, 255, 255, 255));
    // Настоящая коробка: 8 углов проецируются по отдельности и соединяются
    // 12 рёбрами куба. drawOutlinedAABB строит ломаную из точек, отсортированных
    // по углу, — для куба это «звезда» мимо блока. Здесь геометрия честная.
    static void drawBox3D(const AABB& aabb, const ImColor& color, bool filled = false,
                          float thickness = 1.6f);
    static bool worldToScreen(glm::vec3 pos, ImVec2& screenPos);
};