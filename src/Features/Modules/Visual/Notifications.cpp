//
// Notifications — «этикетки» в углу экрана (по умолчанию — правый нижний).
//
// Дизайн намеренно нешаблонный и полностью монохромный:
//   • плоская чёрная подложка без градиентов, скруглений и теней —
//     квадратные углы, тонкая серая рамка;
//   • сверху карточки — светлая линейка во всю ширину (как край ярлыка);
//   • тип события — НЕ цветом и НЕ значком, а словом в рамке: [ON] [OFF]
//     [WARN] [ERR] [INFO]. Никаких галочек/птичек/крестиков;
//   • заголовок белым, подпись серой; в правом верхнем углу — порядковый
//     номер карточки тусклым мелким кеглем;
//   • внизу — тонкая серая полоса оставшегося времени по дорожке.
// Палитра только чёрно-белая: события различаются словами, как строки лога.
//
// Угол задаётся настройкой Position (Bottom Right / Top Right / Bottom Left /
// Top Left), дефолт — Bottom Right. Внутренняя раскладка всегда слева
// направо ([тег] заголовок); угол меняет лишь позицию стопки и направление
// выезда карточек.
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
#include <cstdio>
#include <string>

namespace
{
    // Метрики фиксированы — без настроек масштаба/плотности.
    constexpr float kPadX       = 12.f;
    constexpr float kPadY       = 10.f;
    constexpr float kTagGap     = 9.f;     // от тега до заголовка
    constexpr float kCardGap    = 8.f;
    constexpr float kMargin     = 14.f;
    constexpr float kRuleH      = 2.f;     // линейка сверху карточки
    constexpr float kInTime     = 0.22f;
    constexpr float kOutTime    = 0.18f;
    constexpr float kTitleSize  = 15.f;
    constexpr float kSubSize    = 12.f;
    constexpr float kTagSize    = 11.f;
    constexpr float kSeqSize    = 11.f;
    constexpr float kTagPadX    = 5.f;     // поля тега по бокам от слова
    constexpr float kTagPadY    = 2.5f;    // поля тега сверху/снизу
    constexpr float kLineGap    = 3.f;     // между заголовком и подписью
    constexpr float kTimeBarH   = 2.f;     // полоса оставшегося времени
    constexpr float kMinWidth   = 180.f;
    constexpr float kMaxWidth   = 440.f;
    constexpr int   kMaxVisible = 6;
    constexpr size_t kMaxStored = 16;

    // Слово тега по типу события. Только буквы — шрифту не нужны редкие глифы.
    const char* tagText(Notifications::Kind kind)
    {
        switch (kind)
        {
            case Notifications::Kind::On:   return "ON";
            case Notifications::Kind::Off:  return "OFF";
            case Notifications::Kind::Warn: return "WARN";
            case Notifications::Kind::Err:  return "ERR";
            case Notifications::Kind::Info:
            default:                        return "INFO";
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

    int alphaOf(float alpha, int base)
    {
        return static_cast<int>(std::clamp(alpha, 0.f, 1.f) * static_cast<float>(base));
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
    entry.seq      = ++mPushCounter;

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
    const float tagH   = font->CalcTextSizeA(kTagSize,   FLT_MAX, 0.f, "Ag").y;
    const float tagBoxH = tagH + kTagPadY * 2.f;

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
        const float bodyH  = (std::max)(textH, tagBoxH);
        const float cardH  = kPadY * 2.f + kRuleH + kTimeBarH + bodyH;

        // Ширина и тег — один раз, при первом кадре карточки.
        if (entry.width <= 0.f)
        {
            entry.titleW    = font->CalcTextSizeA(kTitleSize, FLT_MAX, 0.f, entry.title.c_str()).x;
            entry.subtitleW = hasSub
                ? font->CalcTextSizeA(kSubSize, FLT_MAX, 0.f, entry.subtitle.c_str()).x
                : 0.f;
            entry.tagW = font->CalcTextSizeA(kTagSize, FLT_MAX, 0.f, tagText(entry.kind)).x
                       + kTagPadX * 2.f;

            const float content = (std::max)(entry.titleW, entry.subtitleW);
            const float want    = kPadX * 2.f + entry.tagW + kTagGap + content;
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

        // ── подложка: плоская, квадратная, без градиентов ──────────────────
        drawList->AddRectFilled(min, max,
                                IM_COL32(17, 17, 19, alphaOf(alpha, 236)), 0.f);
        drawList->AddRect(min, max,
                          IM_COL32(235, 235, 235, alphaOf(alpha, 42)), 0.f, 0, 1.f);

        // Светлая линейка по верхнему краю — как срез ярлыка.
        drawList->AddRectFilled({ min.x, min.y },
                                { max.x, min.y + kRuleH },
                                IM_COL32(228, 228, 228, alphaOf(alpha, 205)), 0.f);

        // ── тег события: слово в рамке ─────────────────────────────────────
        const float bodyTop = y + kRuleH + kPadY;
        const float tagX    = x + kPadX;
        const float tagY    = y + kRuleH + kPadY + (bodyH - tagBoxH) * 0.5f;

        drawList->AddRect({ tagX, tagY },
                          { tagX + entry.tagW, tagY + tagBoxH },
                          IM_COL32(230, 230, 230, alphaOf(alpha, 120)), 0.f, 0, 1.f);

        const char* tag = tagText(entry.kind);
        const float tagTextW = font->CalcTextSizeA(kTagSize, FLT_MAX, 0.f, tag).x;
        drawList->AddText(font, kTagSize,
                          { tagX + (entry.tagW - tagTextW) * 0.5f, tagY + kTagPadY },
                          IM_COL32(228, 228, 228, alphaOf(alpha, 240)),
                          tag);

        // ── заголовок и подпись ────────────────────────────────────────────
        const float textX   = tagX + entry.tagW + kTagGap;
        const float textTop = bodyTop + (bodyH - textH) * 0.5f;

        // Порядковый номер в правом верхнем углу — тусклый, мелкий.
        char seqBuf[16];
        std::snprintf(seqBuf, sizeof(seqBuf), "%02d", entry.seq % 100);
        const float seqW = font->CalcTextSizeA(kSeqSize, FLT_MAX, 0.f, seqBuf).x;
        drawList->AddText(font, kSeqSize,
                          { max.x - kPadX - seqW, min.y + kRuleH + kPadY - 1.f },
                          IM_COL32(150, 150, 155, alphaOf(alpha, 190)),
                          seqBuf);

        drawList->AddText(font, kTitleSize, { textX, textTop },
                          IM_COL32(240, 240, 242, alphaOf(alpha, 255)),
                          entry.title.c_str());
        if (hasSub)
            drawList->AddText(font, kSubSize, { textX, textTop + titleH + kLineGap },
                              IM_COL32(148, 148, 153, alphaOf(alpha, 235)),
                              entry.subtitle.c_str());

        // ── полоса оставшегося времени: серая по дорожке ──────────────────
        const float remain = std::clamp(1.f - entry.life / (std::max)(entry.duration, 0.001f), 0.f, 1.f);
        if (remain > 0.01f && outT <= 0.f)
        {
            const float barX = x + kPadX;
            const float barW = entry.width - kPadX * 2.f;
            const float barY = max.y - kPadY - kTimeBarH;
            drawList->AddRectFilled({ barX, barY }, { barX + barW, barY + kTimeBarH },
                                    IM_COL32(235, 235, 235, alphaOf(alpha, 26)), 0.f);
            drawList->AddRectFilled({ barX, barY }, { barX + barW * remain, barY + kTimeBarH },
                                    IM_COL32(225, 225, 225, alphaOf(alpha, 130)), 0.f);
        }
    }

    ImGui::PopFont();
}

void Notifications::onModuleStateChange(ModuleStateChangeEvent& event)
{
    if (event.isCancelled() || !mShowOnToggle.mValue) return;
    if (!event.mModule) return;

    // Тег [ON]/[OFF] говорит сам — подпись не нужна.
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
    // Разделяем их, чтобы карточка выглядела как toggle-карточка ([ON] Aura).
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
