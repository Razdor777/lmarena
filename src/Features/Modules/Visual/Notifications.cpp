//
// Notifications — карточки-строки (правый нижний угол по умолчанию).
//
// Как это выглядит:
//   ▍ ⬤  Java Edition            <- заголовок (белый)
//   ▍    enabled                 <- подпись (серый)
//   ▔▔▔▔▔▔▔▔▔▔▔▔▔▔▔             <- тонкая линия оставшегося времени
//
//   ▍ — полоска-акцент в цвет события (мятная = включено, пепельная = выключено,
//       янтарная = предупреждение, коралловая = ошибка, лазурная = инфо);
//   ⬤ — круг со знаком события, рисуется линиями и кругами (без глифов шрифта).
//
// Почему так, а не как раньше:
//   • карточка стала ниже и «тише»: одна строка текста + подпись, без квадрата
//     значка, съедавшего половину высоты;
//   • вместо длинной полосы внутри карточки — тонкая линия по низу с отступом,
//     она не спорит с текстом;
//   • вместо «вылета» из-за края — короткий въезд с мягким замедлением и
//     такой же мягкий уход;
//   • тексты чистятся и меряются один раз при создании карточки.
//
// Ничего дороже AddRectFilled / AddRect / AddCircleFilled / AddLine / AddText
// в кадре нет: блюра, теней-блюра, шиммера и пульсаций здесь не будет.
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
    // ── метрики (фиксированные, без настроек) ───────────────────────────────
    constexpr float kPadX      = 14.f;
    constexpr float kPadY      = 10.f;
    constexpr float kIcon      = 20.f;   // диаметр круга со знаком
    constexpr float kIconGap   = 11.f;   // от круга до текста
    constexpr float kCardGap   = 7.f;
    constexpr float kMargin    = 14.f;
    constexpr float kRadius    = 8.f;
    constexpr float kAccentW   = 3.f;    // полоска-акцент у левого края
    constexpr float kInTime    = 0.20f;
    constexpr float kOutTime   = 0.16f;
    constexpr float kFontTitle = 15.f;
    constexpr float kFontSub   = 12.5f;
    constexpr float kLineGap   = 2.f;    // между заголовком и подписью
    constexpr float kMinWidth  = 190.f;
    constexpr float kMaxWidth  = 420.f;
    constexpr size_t kMaxStored = 16;

    // ── цвета событий ───────────────────────────────────────────────────────
    ImU32 accentColor(Notifications::Icon icon, float alpha)
    {
        const int a = static_cast<int>(std::clamp(alpha, 0.f, 1.f) * 255.f);
        switch (icon)
        {
            case Notifications::Icon::Success:  return IM_COL32(112, 231, 168, a); // мята
            case Notifications::Icon::Disabled: return IM_COL32(150, 156, 170, a); // пепел
            case Notifications::Icon::Warning:  return IM_COL32(247, 196, 108, a); // янтарь
            case Notifications::Icon::Error:    return IM_COL32(247, 118, 118, a); // коралл
            case Notifications::Icon::Info:
            default:                            return IM_COL32(126, 176, 255, a); // лазурь
        }
    }

    // Знак события — примитивами. Дешевле текста и не зависит от шрифта клиента.
    void drawGlyph(ImDrawList* dl, Notifications::Icon icon, ImVec2 c, ImU32 color)
    {
        constexpr float th = 1.9f;
        switch (icon)
        {
            case Notifications::Icon::Success:
                dl->AddLine({ c.x - 4.2f, c.y + 0.1f }, { c.x - 1.2f, c.y + 3.3f }, color, th);
                dl->AddLine({ c.x - 1.2f, c.y + 3.3f }, { c.x + 4.4f, c.y - 3.4f }, color, th);
                break;

            case Notifications::Icon::Error:
                dl->AddLine({ c.x - 3.6f, c.y - 3.6f }, { c.x + 3.6f, c.y + 3.6f }, color, th);
                dl->AddLine({ c.x + 3.6f, c.y - 3.6f }, { c.x - 3.6f, c.y + 3.6f }, color, th);
                break;

            case Notifications::Icon::Warning:
                dl->AddLine({ c.x, c.y - 4.3f }, { c.x, c.y + 1.1f }, color, th);
                dl->AddCircleFilled({ c.x, c.y + 3.9f }, 1.3f, color, 8);
                break;

            case Notifications::Icon::Disabled:
                dl->AddLine({ c.x - 3.8f, c.y }, { c.x + 3.8f, c.y }, color, th);
                break;

            case Notifications::Icon::Info:
            default:
                dl->AddCircleFilled({ c.x, c.y - 4.0f }, 1.3f, color, 8);
                dl->AddLine({ c.x, c.y - 1.2f }, { c.x, c.y + 4.1f }, color, th);
                break;
        }
    }

    // Настоящий код цвета/стиля Minecraft: 0-9, a-f, k-o, r.
    bool isCodeChar(unsigned char c)
    {
        if (c >= '0' && c <= '9') return true;
        const unsigned char lower = (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
        if (lower >= 'a' && lower <= 'f') return true;
        return lower == 'k' || lower == 'l' || lower == 'm' ||
               lower == 'n' || lower == 'o' || lower == 'r';
    }

    // Убирает §-коды (включая UTF-8 «Â§»), служебные символы и лишние пробелы.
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
                if (i < src.size() && isCodeChar(static_cast<unsigned char>(src[i]))) i += 1;
                continue;
            }

            // Одиночный 0xA7 (Latin-1), но не хвост UTF-8: 'Ч' = D0 A7.
            if (c == 0xA7 && (i == 0 || static_cast<unsigned char>(src[i - 1]) < 0xC0))
            {
                i += 1;
                if (i < src.size() && isCodeChar(static_cast<unsigned char>(src[i]))) i += 1;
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

    // Плавное замедление: быстро появляется, мягко останавливается.
    float easeOutCubic(float t)
    {
        t = std::clamp(t, 0.f, 1.f);
        const float inv = 1.f - t;
        return 1.f - inv * inv * inv;
    }

    ImU32 withAlpha(ImU32 col, float mul)
    {
        const int a = static_cast<int>((col >> IM_COL32_A_SHIFT & 0xFF) * mul);
        return (col & ~IM_COL32_A_MASK) |
               (static_cast<ImU32>(std::clamp(a, 0, 255)) << IM_COL32_A_SHIFT);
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

    // Одно и то же уведомление не копится стопкой: старое убираем и показываем
    // заново с нулевым таймером — так видно, что событие повторилось.
    const auto same = std::find_if(mEntries.begin(), mEntries.end(), [&](const Entry& e)
    {
        return e.title == entry.title && e.subtitle == entry.subtitle && e.icon == entry.icon;
    });
    if (same != mEntries.end()) mEntries.erase(same);

    mEntries.push_back(std::move(entry));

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

    const float titleH = font->CalcTextSizeA(kFontTitle, FLT_MAX, 0.f, "Ag").y;
    const float subH   = font->CalcTextSizeA(kFontSub,   FLT_MAX, 0.f, "Ag").y;
    const bool  fromBottom = mPosition.mValue == Position::BottomRight;

    const int maxVisible = std::clamp(static_cast<int>(mMaxCards.mValue + 0.5f), 1, 8);

    // Курсор: для нижнего угла идём вверх от края экрана, для верхнего — вниз.
    float cursorY = fromBottom ? (screen.y - kMargin) : kMargin;
    int   drawn   = 0;

    for (auto it = mEntries.rbegin(); it != mEntries.rend() && drawn < maxVisible; ++it, ++drawn)
    {
        Entry& entry = *it;

        const bool  hasSub = !entry.subtitle.empty();
        const float textH  = titleH + (hasSub ? (kLineGap + subH) : 0.f);
        const float contentH = (std::max)(textH, kIcon);
        const float cardH  = kPadY * 2.f + contentH + 4.f; // +4 под линию времени

        // Ширина считается один раз — при первом кадре карточки.
        if (entry.width <= 0.f)
        {
            entry.titleW = font->CalcTextSizeA(kFontTitle, FLT_MAX, 0.f, entry.title.c_str()).x;
            entry.subtitleW = hasSub
                ? font->CalcTextSizeA(kFontSub, FLT_MAX, 0.f, entry.subtitle.c_str()).x
                : 0.f;

            const float content = (std::max)(entry.titleW, entry.subtitleW);
            entry.width = std::clamp(kPadX * 2.f + kIcon + kIconGap + content,
                                     kMinWidth, (std::min)(kMaxWidth, screen.x - kMargin * 2.f));
        }

        const float cardY = fromBottom ? (cursorY - cardH) : cursorY;
        cursorY = fromBottom ? (cardY - kCardGap) : (cardY + cardH + kCardGap);

        // ── анимация ──────────────────────────────────────────────────────
        const float inT  = std::clamp(entry.life / kInTime, 0.f, 1.f);
        const float outT = entry.life > entry.duration
            ? std::clamp((entry.life - entry.duration) / kOutTime, 0.f, 1.f)
            : 0.f;

        const float in  = easeOutCubic(inT);
        const float out = easeOutCubic(outT);
        const float alpha = std::clamp(in * (1.f - out), 0.f, 1.f);
        if (alpha <= 0.01f) continue;

        // Въезд справа: сдвиг уменьшается до нуля; уход — снова вправо.
        const float slide = (1.f - in) * (entry.width + kMargin + 10.f)
                          + out * (entry.width + kMargin + 10.f);

        const float x = screen.x - kMargin - entry.width + slide;
        const float y = cardY + (1.f - in) * 4.f;

        const ImVec2 min(x, y);
        const ImVec2 max(x + entry.width, y + cardH);

        const ImU32 accent = accentColor(entry.icon, alpha);

        // ── тень (одна заливка со смещением) ─────────────────────────────
        drawList->AddRectFilled({ min.x + 2.f, min.y + 3.f }, { max.x + 2.f, max.y + 3.f },
                                IM_COL32(0, 0, 0, static_cast<int>(78 * alpha)), kRadius);

        // ── подложка ─────────────────────────────────────────────────────
        drawList->AddRectFilled(min, max, IM_COL32(15, 16, 20, static_cast<int>(238 * alpha)), kRadius);

        // Очень слабый цветной «подмес» от акцента к правому краю: карточка не
        // выглядит просто серым прямоугольником, но и не светится.
        drawList->AddRectFilled(min, { min.x + entry.width * 0.55f, max.y },
                                withAlpha(accent, 0.045f), kRadius);

        // ── рамка: сверху чуть светлее (мягкий блик) ──────────────────────
        drawList->AddRect(min, max, IM_COL32(255, 255, 255, static_cast<int>(22 * alpha)),
                          kRadius, 0, 1.f);
        drawList->AddLine({ min.x + kRadius, min.y + 0.5f },
                          { max.x - kRadius, min.y + 0.5f },
                          IM_COL32(255, 255, 255, static_cast<int>(16 * alpha)), 1.f);

        // ── полоска-акцент ────────────────────────────────────────────────
        drawList->AddRectFilled({ min.x + 1.f, min.y + 9.f },
                                { min.x + 1.f + kAccentW, max.y - 9.f },
                                withAlpha(accent, 0.95f), kAccentW * 0.5f);

        // ── круг со знаком ────────────────────────────────────────────────
        const float iconCx = min.x + kPadX + kAccentW + kIcon * 0.5f;
        const float iconCy = y + (cardH - 4.f) * 0.5f;
        drawList->AddCircleFilled({ iconCx, iconCy }, kIcon * 0.5f,
                                  withAlpha(accent, 0.16f), 20);
        drawList->AddCircle({ iconCx, iconCy }, kIcon * 0.5f,
                            withAlpha(accent, 0.45f), 20, 1.f);
        drawGlyph(drawList, entry.icon, { iconCx, iconCy }, withAlpha(accent, 0.95f));

        // ── текст ─────────────────────────────────────────────────────────
        const float textX   = min.x + kPadX + kAccentW + kIcon + kIconGap;
        const float textTop = y + kPadY + ((contentH - textH) * 0.5f);

        drawList->AddText(font, kFontTitle, { textX, textTop },
                          IM_COL32(242, 244, 248, static_cast<int>(255 * alpha)),
                          entry.title.c_str());

        if (hasSub)
        {
            drawList->AddText(font, kFontSub, { textX, textTop + titleH + kLineGap },
                              IM_COL32(148, 154, 168, static_cast<int>(240 * alpha)),
                              entry.subtitle.c_str());
        }

        // ── линия оставшегося времени ─────────────────────────────────────
        const float life01 = std::clamp(1.f - entry.life / (std::max)(entry.duration, 0.001f), 0.f, 1.f);
        if (life01 > 0.005f && outT <= 0.f)
        {
            const float lineY = max.y - 3.f;
            const float fromX = min.x + kRadius;
            const float toX   = max.x - kRadius;
            drawList->AddLine({ fromX, lineY }, { toX, lineY },
                              IM_COL32(255, 255, 255, static_cast<int>(14 * alpha)), 2.f);
            drawList->AddLine({ fromX, lineY }, { fromX + (toX - fromX) * life01, lineY },
                              withAlpha(accent, 0.7f), 2.f);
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
        const size_t enabledLen  = 8;
        const size_t disabledLen = 9;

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
