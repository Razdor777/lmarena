//
// Notifications — карточки-«стикеры» в углу экрана (по умолчанию — правый нижний).
//
// Вид: тёмная карточка с белой окантовкой (как вырубной стикер), слева —
// рисованная эмблема события цветом темы клиента. Эмблемы рисуются
// примитивами ImGui (линии/полигоны/окружности) — шрифтовых глифов не
// нужно, и текстовых ярлыков типа «Info» тоже нет: тип события читается
// по символу. Молния — включено, пустой квадрат — выключено, треугольник —
// предупреждение, октагон — ошибка, круг — информация. Дальше заголовок
// белым, подпись серой, внизу — тонкая полоса оставшегося времени.
//
// Угол задаётся настройкой Position (Bottom Right / Top Right / Bottom Left /
// Top Left), дефолт — Bottom Right. Внутренняя раскладка всегда слева
// направо ([эмблема] заголовок); угол меняет лишь позицию стопки и
// направление выезда карточек.
//
// Текст чистится один раз при создании карточки (§-коды Minecraft, служебные
// символы), ширина считается на первом кадре и кэшируется: рендер только рисует.
//

#include "Notifications.hpp"

#include <Features/Events/ConnectionRequestEvent.hpp>
#include <Features/Events/NotifyEvent.hpp>
#include <Features/Events/RenderEvent.hpp>
#include <Utils/FontHelper.hpp>
#include <Utils/MiscUtils/ColorUtils.hpp>

#include <algorithm>
#include <cmath>
#include <string>

namespace
{
    // Метрики фиксированы — без настроек масштаба/плотности.
    constexpr float kPadX       = 14.f;
    constexpr float kPadY       = 11.f;
    constexpr float kEmblem     = 34.f;    // диаметр диска с эмблемой
    constexpr float kEmblemGap  = 12.f;    // от диска до текста
    constexpr float kCardGap    = 9.f;
    constexpr float kMargin     = 14.f;
    constexpr float kRounding   = 10.f;    // скругление стикера
    constexpr float kInTime     = 0.24f;
    constexpr float kOutTime    = 0.20f;
    constexpr float kTitleSize  = 15.f;
    constexpr float kSubSize    = 12.5f;
    constexpr float kLineGap    = 3.f;     // между заголовком и подписью
    constexpr float kTimeBarH   = 3.f;     // полоса оставшегося времени
    constexpr float kTimeBarY   = 8.f;     // резерв под полосой (отступ от текста)
    constexpr float kMinWidth   = 190.f;
    constexpr float kMaxWidth   = 440.f;
    constexpr int   kMaxVisible = 6;
    constexpr size_t kMaxStored = 16;

    int alphaOf(float alpha, int base)
    {
        return static_cast<int>(std::clamp(alpha, 0.f, 1.f) * static_cast<float>(base));
    }

    ImU32 mulAlpha(const ImColor& c, float mul)
    {
        const float a = std::clamp(c.Value.w * std::clamp(mul, 0.f, 1.f), 0.f, 1.f);
        return IM_COL32(static_cast<int>(c.Value.x * 255.f),
                        static_cast<int>(c.Value.y * 255.f),
                        static_cast<int>(c.Value.z * 255.f),
                        static_cast<int>(a * 255.f));
    }

    // ── Эмблемы события: рисуются линиями/полигонами, без глифов шрифта. ──
    // c — центр, s — половина размера вписанной фигуры (~12).
    void drawEmblem(ImDrawList* dl, Notifications::Kind kind, ImVec2 c, float s, ImU32 col)
    {
        const float th = 2.4f;
        switch (kind)
        {
            case Notifications::Kind::On:
            {
                // Молния — залитый полигон в цвете темы.
                const ImVec2 pts[] = {
                    { c.x - 0.24f * s, c.y - 1.05f * s },
                    { c.x + 0.58f * s, c.y - 1.05f * s },
                    { c.x + 0.16f * s, c.y - 0.24f * s },
                    { c.x + 0.66f * s, c.y - 0.24f * s },
                    { c.x - 0.42f * s, c.y + 1.05f * s },
                    { c.x - 0.08f * s, c.y + 0.08f * s },
                    { c.x - 0.66f * s, c.y + 0.08f * s },
                };
                dl->AddConvexPolyFilled(pts, 7, col);
                break;
            }
            case Notifications::Kind::Off:
            {
                // Пустой квадрат с точкой внутри — «выключено».
                const float h = s * 0.85f;
                dl->AddRect({ c.x - h, c.y - h }, { c.x + h, c.y + h }, col, 4.f, 0, th);
                dl->AddRectFilled({ c.x - 2.f, c.y - 2.f }, { c.x + 2.f, c.y + 2.f }, col, 1.f);
                break;
            }
            case Notifications::Kind::Warn:
            {
                // Треугольник с восклицанием штрихами.
                const ImVec2 top(c.x, c.y - s);
                const ImVec2 bl(c.x - s * 0.95f, c.y + s * 0.82f);
                const ImVec2 br(c.x + s * 0.95f, c.y + s * 0.82f);
                dl->AddLine(top, br, col, th);
                dl->AddLine(br, bl, col, th);
                dl->AddLine(bl, top, col, th);
                dl->AddLine({ c.x, c.y - s * 0.25f }, { c.x, c.y + s * 0.34f }, col, th + 0.3f);
                dl->AddCircleFilled({ c.x, c.y + s * 0.66f }, 1.9f, col, 10);
                break;
            }
            case Notifications::Kind::Err:
            {
                // Октагон с крестом.
                ImVec2 pts[8];
                for (int i = 0; i < 8; ++i)
                {
                    const float a = (22.5f + 45.f * static_cast<float>(i)) * 3.14159265f / 180.f;
                    pts[i] = { c.x + std::cos(a) * s, c.y + std::sin(a) * s };
                }
                dl->AddPolyline(pts, 8, col, true, th);
                const float d = s * 0.46f;
                dl->AddLine({ c.x - d, c.y - d }, { c.x + d, c.y + d }, col, th + 0.2f);
                dl->AddLine({ c.x + d, c.y - d }, { c.x - d, c.y + d }, col, th + 0.2f);
                break;
            }
            case Notifications::Kind::Info:
            default:
            {
                // Круг с «i» штрихами.
                dl->AddCircle(c, s * 0.95f, col, 28, th);
                dl->AddCircleFilled({ c.x, c.y - s * 0.42f }, 2.f, col, 10);
                dl->AddLine({ c.x, c.y - s * 0.05f }, { c.x, c.y + s * 0.58f }, col, th + 0.2f);
                break;
            }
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

void Notifications::push(std::string title, Kind kind, float duration, std::string subtitle)
{
    Entry entry;
    entry.title    = cleanText(title);
    entry.subtitle = cleanText(subtitle);
    if (entry.title.empty() && entry.subtitle.empty()) return;
    if (entry.title.empty()) std::swap(entry.title, entry.subtitle);

    entry.kind     = kind;
    entry.duration = std::clamp(duration, 0.5f, 60.f);

    // Одно и то же уведомление не копится стопкой: старую убираем и показываем
    // заново уже с нулевым таймером (видно, что событие повторилось).
    const auto same = std::find_if(mEntries.begin(), mEntries.end(), [&](const Entry& e)
    {
        return e.title == entry.title && e.subtitle == entry.subtitle && e.kind == entry.kind;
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
        const float bodyH  = (std::max)(textH, kEmblem);
        const float cardH  = kPadY * 2.f + kTimeBarY + kTimeBarH + bodyH;

        // Ширина — один раз, при первом кадре карточки.
        if (entry.width <= 0.f)
        {
            entry.titleW    = font->CalcTextSizeA(kTitleSize, FLT_MAX, 0.f, entry.title.c_str()).x;
            entry.subtitleW = hasSub
                ? font->CalcTextSizeA(kSubSize, FLT_MAX, 0.f, entry.subtitle.c_str()).x
                : 0.f;

            const float content = (std::max)(entry.titleW, entry.subtitleW);
            const float want    = kPadX * 2.f + kEmblem + kEmblemGap + content;
            entry.width = std::clamp(want, kMinWidth,
                                     (std::min)(kMaxWidth, screen.x - kMargin * 2.f));
        }

        const float cardY = fromBottom ? (cursorY - cardH) : cursorY;
        cursorY = fromBottom ? (cardY - kCardGap) : (cardY + cardH + kCardGap);

        // Анимации: вход — easeOutQuint (выезд из угла), выход — easeInQuad
        // (уезд обратно в угол), прозрачность чуть быстрее геометрии.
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
        const float y      = cardY;

        const ImVec2 min(x, y);
        const ImVec2 max(x + entry.width, y + cardH);

        // ── стикер: тёмная заливка + белая окантовка-вырубка ───────────────
        drawList->AddRectFilled(min, max,
                                IM_COL32(18, 18, 22, alphaOf(alpha, 240)), kRounding);
        drawList->AddRect(min, max,
                          IM_COL32(240, 240, 240, alphaOf(alpha, 215)), kRounding, 0, 2.f);

        // ── эмблема в лёгком диске слева ───────────────────────────────────
        const ImVec2 emblemC(x + kPadX + kEmblem * 0.5f,
                             y + kPadY + (bodyH - kEmblem) * 0.5f + kEmblem * 0.5f);
        drawList->AddCircleFilled(emblemC, kEmblem * 0.5f,
                                  IM_COL32(255, 255, 255, alphaOf(alpha, 16)), 28);

        const ImU32 emblemCol = entry.kind == Kind::Off
            ? IM_COL32(158, 158, 163, alphaOf(alpha, 255))
            : mulAlpha(ColorUtils::getStaticAccentColor(0.f), alpha);
        drawEmblem(drawList, entry.kind, emblemC, 12.f, emblemCol);

        // ── заголовок и подпись ────────────────────────────────────────────
        const float textX   = x + kPadX + kEmblem + kEmblemGap;
        const float textTop = y + kPadY + (bodyH - textH) * 0.5f;

        drawList->AddText(font, kTitleSize, { textX, textTop },
                          IM_COL32(245, 245, 247, alphaOf(alpha, 255)),
                          entry.title.c_str());
        if (hasSub)
            drawList->AddText(font, kSubSize, { textX, textTop + titleH + kLineGap },
                              IM_COL32(158, 158, 163, alphaOf(alpha, 240)),
                              entry.subtitle.c_str());

        // ── полоса оставшегося времени в цвете темы ───────────────────────
        const float remain = std::clamp(1.f - entry.life / (std::max)(entry.duration, 0.001f), 0.f, 1.f);
        if (remain > 0.01f && outT <= 0.f)
        {
            const float barX = x + kPadX;
            const float barW = entry.width - kPadX * 2.f;
            const float barY = max.y - kPadY - kTimeBarH;
            drawList->AddRectFilled({ barX, barY }, { barX + barW, barY + kTimeBarH },
                                    IM_COL32(255, 255, 255, alphaOf(alpha, 26)), kTimeBarH * 0.5f);
            drawList->AddRectFilled({ barX, barY }, { barX + barW * remain, barY + kTimeBarH },
                                    mulAlpha(ColorUtils::getStaticAccentColor(0.f), alpha * 0.9f),
                                    kTimeBarH * 0.5f);
        }
    }

    ImGui::PopFont();
}

void Notifications::onModuleStateChange(ModuleStateChangeEvent& event)
{
    if (event.isCancelled() || !mShowOnToggle.mValue) return;
    if (!event.mModule) return;

    push(event.mModule->getName(),
         event.mEnabled ? Kind::On : Kind::Off,
         mDuration.mValue);
}

void Notifications::onConnectionRequestEvent(ConnectionRequestEvent& event)
{
    if (!mShowOnJoin.mValue) return;
    if (!event.mServerAddress) return;

    push("Connecting", Kind::Info, mDuration.mValue, *event.mServerAddress);
}

void Notifications::onNotifyEvent(NotifyEvent& event)
{
    const Notification& notification = event.mNotification;

    Kind kind = Kind::Info;
    if (notification.mType == Notification::Type::Warning) kind = Kind::Warn;
    else if (notification.mType == Notification::Type::Error) kind = Kind::Err;

    std::string title = notification.mMessage;
    std::string subtitle;

    // Другие части клиента до сих пор формируют сообщения вида "Aura enabled".
    // Разделяем их, чтобы карточка выглядела как toggle-карточка (молния + Aura).
    if (kind == Kind::Info)
    {
        constexpr const char* kEnabled  = " enabled";
        constexpr const char* kDisabled = " disabled";

        const std::string clean = cleanText(title);
        const size_t enabledLen  = 8; // strlen(kEnabled)
        const size_t disabledLen = 9; // strlen(kDisabled)

        if (clean.size() > enabledLen &&
            clean.compare(clean.size() - enabledLen, enabledLen, kEnabled) == 0)
        {
            title = clean.substr(0, clean.size() - enabledLen);
            kind  = Kind::On;
        }
        else if (clean.size() > disabledLen &&
                 clean.compare(clean.size() - disabledLen, disabledLen, kDisabled) == 0)
        {
            title = clean.substr(0, clean.size() - disabledLen);
            kind  = Kind::Off;
        }
    }

    push(title, kind, std::clamp(notification.mDuration, 0.5f, 60.f), subtitle);
}
