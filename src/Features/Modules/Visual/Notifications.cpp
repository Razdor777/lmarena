//
// Notifications — карточки в углу экрана (по умолчанию — правый нижний).
//
// Дизайн с нуля, примитивами ImGui (без блюра, теней и картинок):
//   • вертикальный градиент подложки (тёмный шифер сверху → почти чёрный снизу);
//   • цветная полоса-акцент у внешнего края карточки (тип события — по цвету);
//   • значок в тонированном кружке рядом с полосой;
//   • заголовок жирным кеглем, подпись-серый мелким кеглем;
//   • тонкая полоса оставшегося времени в цвете события у нижнего края;
//   • вход: выезд из угла с лёгким подъёмом, выход: фейд + уезд;
//   • новые карточки — ближе к углу, старые сдвигаются от него.
//
// Угол задаётся настройкой Position (Bottom Right / Top Right / Bottom Left /
// Top Left), дефолт — Bottom Right. Анимация и геометрия зеркалятся под угол:
// карточка всегда «выезжает» из своего угла экрана.
//
// Текст чистится один раз при создании карточки (§-коды Minecraft, служебные
// символы), ширина считается на первом кадре и кэшируется: рендер только рисует.
//

#include "Notifications.hpp"

#include <Features/Events/ConnectionRequestEvent.hpp>
#include <Features/Events/NotifyEvent.hpp>
#include <Features/Events/RenderEvent.hpp>
#include <Utils/FontHelper.hpp>

#include <algorithm>
#include <string>

namespace
{
    // Метрики фиксированы — без настроек масштаба/плотности.
    constexpr float kPadX       = 14.f;
    constexpr float kPadY       = 11.f;
    constexpr float kChip       = 26.f;    // диаметр кружка со значком
    constexpr float kChipGap    = 12.f;    // от кружка до текста
    constexpr float kCardGap    = 9.f;
    constexpr float kMargin     = 14.f;
    constexpr float kRounding   = 12.f;
    constexpr float kAccentW    = 4.f;     // полоса-акцент у внешнего края
    constexpr float kAccentGap  = 10.f;    // от полосы до кружка
    constexpr float kInTime     = 0.24f;
    constexpr float kOutTime    = 0.20f;
    constexpr float kTitleSize  = 16.f;
    constexpr float kSubSize    = 12.5f;
    constexpr float kMinWidth   = 190.f;
    constexpr float kMaxWidth   = 440.f;
    constexpr float kLineGap    = 3.f;     // между заголовком и подписью
    constexpr float kTimeBarH   = 2.5f;    // полоса оставшегося времени
    constexpr float kTimeBarY   = 5.f;     // отступ полосы от низа карточки
    constexpr int   kMaxVisible = 6;
    constexpr size_t kMaxStored = 16;

    // Цвет события. Яркий, но не кислотный: читается на тёмной подложке сразу.
    ImU32 accentColor(Notifications::Icon icon, float alpha)
    {
        const int a = static_cast<int>(std::clamp(alpha, 0.f, 1.f) * 255.f);
        switch (icon)
        {
            case Notifications::Icon::Success:  return IM_COL32(110, 231, 173, a); // мята — включено
            case Notifications::Icon::Disabled: return IM_COL32(148, 154, 168, a); // пепел — выключено
            case Notifications::Icon::Warning:  return IM_COL32(247, 196, 108, a); // янтарь
            case Notifications::Icon::Error:    return IM_COL32(247, 121, 121, a); // коралл
            case Notifications::Icon::Info:
            default:                            return IM_COL32(129, 178, 255, a); // лазурь
        }
    }

    ImU32 withAlphaMul(ImU32 col, float mul)
    {
        const int a = static_cast<int>((col >> IM_COL32_A_SHIFT & 0xFF) * mul);
        return (col & ~IM_COL32_A_MASK) |
               (static_cast<ImU32>(std::clamp(a, 0, 255)) << IM_COL32_A_SHIFT);
    }

    // Значок линиями/точками внутри кружка: не требует глифов в шрифте.
    void drawGlyph(ImDrawList* dl, Notifications::Icon icon, ImVec2 c, ImU32 color)
    {
        constexpr float th = 2.1f;
        switch (icon)
        {
            case Notifications::Icon::Success: // галочка
                dl->AddLine({ c.x - 4.8f, c.y + 0.3f }, { c.x - 1.4f, c.y + 3.9f }, color, th);
                dl->AddLine({ c.x - 1.4f, c.y + 3.9f }, { c.x + 5.0f, c.y - 3.9f }, color, th);
                break;

            case Notifications::Icon::Error: // крест
                dl->AddLine({ c.x - 4.0f, c.y - 4.0f }, { c.x + 4.0f, c.y + 4.0f }, color, th);
                dl->AddLine({ c.x + 4.0f, c.y - 4.0f }, { c.x - 4.0f, c.y + 4.0f }, color, th);
                break;

            case Notifications::Icon::Warning: // "!"
                dl->AddLine({ c.x, c.y - 4.8f }, { c.x, c.y + 1.3f }, color, th);
                dl->AddCircleFilled({ c.x, c.y + 4.3f }, 1.5f, color, 10);
                break;

            case Notifications::Icon::Disabled: // минус
                dl->AddLine({ c.x - 4.4f, c.y }, { c.x + 4.4f, c.y }, color, th);
                break;

            case Notifications::Icon::Info:
            default: // "i"
                dl->AddCircleFilled({ c.x, c.y - 4.6f }, 1.5f, color, 10);
                dl->AddLine({ c.x, c.y - 1.4f }, { c.x, c.y + 4.6f }, color, th);
                break;
        }
    }

    // Настоящий код цвета/стиля Minecraft: 0-9, a-f, k-o, r.
    bool isMcCodeChar(unsigned char c)
    {
        if (c >= '0' && c <= '9') return true;
        const unsigned char lower = (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
        if (lower >= 'a' && lower <= 'f') return true;
        return lower == 'k' || lower == 'l' || lower == 'm' || lower == 'n' || lower == 'o' || lower == 'r';
    }

    // Убирает §-коды (включая UTF-8 «Â§»), служебные символы, схлопывает пробелы.
    std::string cleanText(const std::string& src)
    {
        std::string out;
        out.reserve(src.size());

        for (size_t i = 0; i < src.size(); )
        {
            const unsigned char c = static_cast<unsigned char>(src[i]);

            // UTF-8 «§» = C2 A7
            if (c == 0xC2 && i + 1 < src.size() && static_cast<unsigned char>(src[i + 1]) == 0xA7)
            {
                i += 2;
                if (i < src.size() && isMcCodeChar(static_cast<unsigned char>(src[i]))) i += 1;
                continue;
            }

            // Одиночный 0xA7 (Latin-1) — не хвостовой байт UTF-8 ('Ч' = D0 A7).
            if (c == 0xA7 && (i == 0 || static_cast<unsigned char>(src[i - 1]) < 0xC0))
            {
                i += 1;
                if (i < src.size() && isMcCodeChar(static_cast<unsigned char>(src[i]))) i += 1;
                continue;
            }

            if (c < 0x20 && c != '\t') { i += 1; continue; }

            out += src[i++];
        }

        std::string trimmed;
        trimmed.reserve(out.size());
        bool lastSpace = true;
        for (char ch : out)
        {
            const bool isSpace = (ch == ' ' || ch == '\t');
            if (isSpace) { if (!lastSpace) trimmed += ' '; }
            else         { trimmed += ch; }
            lastSpace = isSpace;
        }
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
        return trimmed;
    }

    float easeOutQuint(float t)
    {
        t = std::clamp(t, 0.f, 1.f);
        const float inv = 1.f - t;
        return 1.f - inv * inv * inv * inv * inv;
    }
}

void Notifications::onEnable()
{
    gFeatureManager->mDispatcher->listen<NotifyEvent,            &Notifications::onNotifyEvent>(this);
    gFeatureManager->mDispatcher->listen<ModuleStateChangeEvent, &Notifications::onModuleStateChange>(this);
    gFeatureManager->mDispatcher->listen<ConnectionRequestEvent, &Notifications::onConnectionRequestEvent>(this);
}

void Notifications::onDisable()
{
    gFeatureManager->mDispatcher->deafen<NotifyEvent,            &Notifications::onNotifyEvent>(this);
    gFeatureManager->mDispatcher->deafen<ModuleStateChangeEvent, &Notifications::onModuleStateChange>(this);
    gFeatureManager->mDispatcher->deafen<ConnectionRequestEvent, &Notifications::onConnectionRequestEvent>(this);

    mEntries.clear();
}

void Notifications::push(std::string title, Icon icon, float duration, std::string subtitle)
{
    Entry entry;
    entry.title    = cleanText(title);
    entry.subtitle = cleanText(subtitle);
    if (entry.title.empty() && entry.subtitle.empty()) return;
    if (entry.title.empty()) std::swap(entry.title, entry.subtitle);

    entry.icon     = icon;
    entry.duration = std::clamp(duration, 0.5f, 60.f);
    entry.seed     = static_cast<float>(++mPushCounter % 8) * 0.35f;

    // Одно и то же уведомление не копится стопкой: старую убираем и показываем
    // заново уже с нулевым таймером (видно, что событие повторилось).
    const auto same = std::find_if(mEntries.begin(), mEntries.end(), [&](const Entry& e)
    {
        return e.title == entry.title && e.subtitle == entry.subtitle && e.icon == entry.icon;
    });
    if (same != mEntries.end()) mEntries.erase(same);

    mEntries.push_back(std::move(entry));

    // Спам событий не должен копить карточки бесконечно.
    while (mEntries.size() > kMaxStored)
        mEntries.erase(mEntries.begin());
}

void Notifications::onRenderEvent(RenderEvent& event)
{
    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    if (!drawList) return;

    const float  delta  = std::clamp(ImGui::GetIO().DeltaTime, 0.0001f, 0.1f);
    const ImVec2 screen = ImGui::GetIO().DisplaySize;

    for (auto& entry : mEntries)
        entry.life += delta;

    std::erase_if(mEntries, [](const Entry& entry)
    {
        return entry.life > entry.duration + kOutTime;
    });

    if (mEntries.empty()) return;

    FontHelper::pushPrefFont(false);
    ImFont* font = ImGui::GetFont();
    if (!font)
    {
        ImGui::PopFont();
        return;
    }

    const float titleH = font->CalcTextSizeA(kTitleSize, FLT_MAX, 0.f, "Ag").y;
    const float subH   = font->CalcTextSizeA(kSubSize,   FLT_MAX, 0.f, "Ag").y;

    // Угол: карточки прижаты к нему, новые — ближе к углу, старые — дальше
    // (вверх от нижнего угла / вниз от верхнего). По X — к левому/правому краю.
    const bool fromBottom = mPosition.mValue == Position::BottomRight ||
                            mPosition.mValue == Position::BottomLeft;
    const bool fromRight  = mPosition.mValue == Position::BottomRight ||
                            mPosition.mValue == Position::TopRight;

    float cursorY = fromBottom ? (screen.y - kMargin) : kMargin;
    int   drawn   = 0;

    for (auto it = mEntries.rbegin(); it != mEntries.rend() && drawn < kMaxVisible; ++it, ++drawn)
    {
        Entry& entry = *it;

        const bool  hasSub = !entry.subtitle.empty();
        const float textH  = titleH + (hasSub ? (kLineGap + subH) : 0.f);
        const float cardH  = kPadY * 2.f + kTimeBarY + kTimeBarH +
                             (std::max)(textH, kChip);

        // Ширина — один раз, при первом кадре карточки.
        if (entry.width <= 0.f)
        {
            entry.titleW    = font->CalcTextSizeA(kTitleSize, FLT_MAX, 0.f, entry.title.c_str()).x;
            entry.subtitleW = hasSub
                ? font->CalcTextSizeA(kSubSize, FLT_MAX, 0.f, entry.subtitle.c_str()).x
                : 0.f;

            const float content = (std::max)(entry.titleW, entry.subtitleW);
            const float want    = kPadX * 2.f + kAccentW + kAccentGap + kChip + kChipGap + content;
            entry.width = std::clamp(want, kMinWidth,
                                     (std::min)(kMaxWidth, screen.x - kMargin * 2.f));
        }

        const float cardY = fromBottom ? (cursorY - cardH) : cursorY;
        cursorY = fromBottom ? (cardY - kCardGap) : (cardY + cardH + kCardGap);

        // Анимации: вход — easeOutQuint (выезд из угла + лёгкий подъём/спуск),
        // выход — easeInQuad (уезд обратно в угол), прозрачность чуть быстрее.
        const float inT     = std::clamp(entry.life / kInTime, 0.f, 1.f);
        const float outT    = entry.life > entry.duration
            ? std::clamp((entry.life - entry.duration) / kOutTime, 0.f, 1.f)
            : 0.f;
        const float easeIn  = easeOutQuint(inT);
        const float easeOut = outT * outT;
        const float alpha   = std::clamp(std::min(easeIn * 1.8f, 1.f) * (1.f - outT), 0.f, 1.f);
        if (alpha <= 0.01f) continue;

        const float hidden = entry.width + kMargin + 10.f;
        const float slide  = (hidden * (1.f - easeIn + easeOut)) * (fromRight ? 1.f : -1.f);
        const float baseX  = fromRight ? (screen.x - kMargin - entry.width) : kMargin;
        const float x      = baseX + slide;
        const float y      = cardY + (1.f - easeIn) * (fromBottom ? 8.f : -8.f) -
                             easeOut * (fromBottom ? 6.f : -6.f);

        const ImVec2 min(x, y);
        const ImVec2 max(x + entry.width, y + cardH);
        const ImU32  accent = accentColor(entry.icon, alpha);

        // ── подложка: вертикальный градиент ───────────────────────────────
        drawList->AddRectFilledMultiColor(
            min, max,
            IM_COL32(30, 33, 42, static_cast<int>(242 * alpha)), // верх-лево
            IM_COL32(24, 26, 34, static_cast<int>(242 * alpha)), // верх-право
            IM_COL32(13, 14, 19, static_cast<int>(242 * alpha)), // низ-право
            IM_COL32(16, 17, 23, static_cast<int>(242 * alpha)));// низ-лево

        // Тонкая светлая рамка по контуру.
        drawList->AddRect(min, max, IM_COL32(255, 255, 255, static_cast<int>(26 * alpha)),
                          kRounding, 0, 1.f);

        // ── полоса-акцент + кружок + текст ───────────────────────────────
        // Справа (правый угол): [текст][кружок][полоса] — полоса у края экрана.
        // Слева (левый угол):   [полоса][кружок][текст] — зеркально.
        // Ширина карточки посчитана ровно под «полоса+кружок+текст», поэтому в
        // обеих раскладках между текстом и кружком остаётся kChipGap.
        const float accentX = fromRight ? (max.x - kPadX - kAccentW)
                                        : (min.x + kPadX);
        const float chipX   = fromRight ? (accentX - kAccentGap - kChip)
                                        : (accentX + kAccentW + kAccentGap);
        const float textX   = fromRight ? (min.x + kPadX)
                                        : (chipX + kChip + kChipGap);

        drawList->AddRectFilled({ accentX, min.y + 7.f },
                                { accentX + kAccentW, max.y - 7.f },
                                withAlphaMul(accent, 0.92f), kAccentW * 0.5f);

        const float chipY = y + (cardH - kChip) * 0.5f - kTimeBarY * 0.5f;
        const ImVec2 chipC(chipX + kChip * 0.5f, chipY + kChip * 0.5f);

        drawList->AddCircleFilled(chipC, kChip * 0.5f, withAlphaMul(accent, 0.16f), 24);
        drawList->AddCircle(chipC, kChip * 0.5f, withAlphaMul(accent, 0.35f), 24, 1.2f);
        drawGlyph(drawList, entry.icon, chipC, withAlphaMul(accent, 0.97f));

        const float textTop = y + (cardH - textH) * 0.5f - kTimeBarY * 0.5f;
        // Лёгкий «подъём» заголовка на входе — карточка собирается из угла.
        const float textY = textTop + entry.seed * (1.f - easeIn) * 0.3f;

        drawList->AddText(font, kTitleSize, { textX, textY },
                          IM_COL32(244, 246, 250, static_cast<int>(255 * alpha)),
                          entry.title.c_str());
        if (hasSub)
            drawList->AddText(font, kSubSize, { textX, textY + titleH + kLineGap },
                              IM_COL32(154, 160, 175, static_cast<int>(235 * alpha)),
                              entry.subtitle.c_str());

        // ── полоса оставшегося времени ───────────────────────────────────
        const float remain = std::clamp(1.f - entry.life / (std::max)(entry.duration, 0.001f), 0.f, 1.f);
        if (remain > 0.01f && outT <= 0.f)
        {
            const float barX = textX;
            const float barW = (max.x - kPadX - textX) * remain;
            drawList->AddRectFilled({ barX, max.y - kTimeBarY - kTimeBarH },
                                    { barX + barW, max.y - kTimeBarY },
                                    withAlphaMul(accent, 0.65f), kTimeBarH * 0.5f);
        }
    }

    ImGui::PopFont();
}

void Notifications::onModuleStateChange(ModuleStateChangeEvent& event)
{
    if (event.isCancelled() || !mShowOnToggle.mValue) return;
    if (!event.mModule) return;

    push(event.mModule->getName(),
         event.mEnabled ? Icon::Success : Icon::Disabled,
         mDuration.mValue,
         event.mEnabled ? "enabled" : "disabled");
}

void Notifications::onConnectionRequestEvent(ConnectionRequestEvent& event)
{
    if (!mShowOnJoin.mValue) return;
    if (!event.mServerAddress) return;

    push("Connecting", Icon::Info, mDuration.mValue, *event.mServerAddress);
}

void Notifications::onNotifyEvent(NotifyEvent& event)
{
    const Notification& notification = event.mNotification;

    Icon icon = Icon::Info;
    if (notification.mType == Notification::Type::Warning) icon = Icon::Warning;
    else if (notification.mType == Notification::Type::Error) icon = Icon::Error;

    std::string title = notification.mMessage;
    std::string subtitle;

    // Другие части клиента до сих пор формируют сообщения вида "Aura enabled".
    // Разделяем их, чтобы карточка выглядела как toggle-карточка.
    if (icon == Icon::Info)
    {
        constexpr const char* kEnabled  = " enabled";
        constexpr const char* kDisabled = " disabled";

        const std::string clean = cleanText(title);
        const size_t enabledLen  = 8; // strlen(kEnabled)
        const size_t disabledLen = 9; // strlen(kDisabled)

        if (clean.size() > enabledLen &&
            clean.compare(clean.size() - enabledLen, enabledLen, kEnabled) == 0)
        {
            title    = clean.substr(0, clean.size() - enabledLen);
            subtitle = "enabled";
            icon     = Icon::Success;
        }
        else if (clean.size() > disabledLen &&
                 clean.compare(clean.size() - disabledLen, disabledLen, kDisabled) == 0)
        {
            title    = clean.substr(0, clean.size() - disabledLen);
            subtitle = "disabled";
            icon     = Icon::Disabled;
        }
    }

    push(title, icon, std::clamp(notification.mDuration, 0.5f, 60.f), subtitle);
}
