#pragma once
#include <Features/FeatureManager.hpp>
#include <Features/Events/NotifyEvent.hpp>

// Notifications — карточки-«стикеры» в углу экрана (по умолчанию ПРАВЫЙ
// НИЖНИЙ). Тёмная карточка с белой окантовкой-«вырубкой», слева — рисованная
// эмблема события в цвете темы клиента (примитивами ImGui, без шрифтовых
// глифов и без текстовых ярлыков): молния — включено, пустой квадрат —
// выключено, треугольник — предупреждение, октагон — ошибка, круг — инфо.
// Дальше заголовок белым и подпись серой; внизу тонкая полоса времени.
// Никакого текста типа события — только символ.
//
// Порядок enum Position специально сохранён (TopRight=0, BottomRight=1),
// чтобы старые конфиги со значениями 0/1 не «перепрыгнули» в другой угол:
// изменился только дефолт — теперь Bottom Right.
//
class Notifications : public ModuleBase<Notifications> {
public:
    enum class Position {
        TopRight,    // 0 — старые конфиги
        BottomRight, // 1 — старые конфиги; теперь дефолт
        TopLeft,
        BottomLeft,
    };

    // Что за событие — показывается эмблемой, не словом.
    enum class Kind {
        On,    // молния
        Off,   // пустой квадрат
        Warn,  // треугольник
        Err,   // октагон
        Info,  // круг
    };

    BoolSetting mShowOnToggle = BoolSetting("Show on toggle", "Show a notification when a module is toggled", true);
    BoolSetting mShowOnJoin = BoolSetting("Show on join", "Show a notification when you join a server", true);
    NumberSetting mDuration = NumberSetting("Duration", "How long toggle / join notifications stay on screen", 3.f, 1.f, 10.f, 0.5f);
    EnumSettingT<Position> mPosition = EnumSettingT<Position>("Position", "Which corner the cards appear in", Position::BottomRight, "Top Right", "Bottom Right", "Top Left", "Bottom Left");

    Notifications() : ModuleBase("Notifications", "Shows notifications on module toggle and other events", ModuleCategory::Visual, 0, true) {
        addSettings(&mShowOnToggle, &mShowOnJoin, &mDuration, &mPosition);

        mNames = {
            {Lowercase, "notifications"},
            {LowercaseSpaced, "notifications"},
            {Normal, "Notifications"},
            {NormalSpaced, "Notifications"}
        };

        gFeatureManager->mDispatcher->listen<RenderEvent, &Notifications::onRenderEvent, nes::event_priority::VERY_LAST>(this);
    }

    void onEnable() override;
    void onDisable() override;
    void onRenderEvent(class RenderEvent& event);
    void onModuleStateChange(ModuleStateChangeEvent& event);
    void onConnectionRequestEvent(class ConnectionRequestEvent& event);
    void onNotifyEvent(class NotifyEvent& event);

private:
    // Одна карточка. Текст чистится от §-кодов, ширина считается один раз
    // при первом кадре — рендер не аллоцирует строки каждый кадр.
    struct Entry {
        std::string title;      // заголовок (уже без §-кодов)
        std::string subtitle;   // подпись или пусто
        Kind        kind = Kind::Info;
        float       duration = 3.f;
        float       life = 0.f;   // секунд на экране
        float       width = 0.f;  // посчитана лениво на первом кадре
        float       titleW = 0.f;
        float       subtitleW = 0.f;
    };

    std::vector<Entry> mEntries;

    void push(std::string title, Kind kind, float duration, std::string subtitle = {});
};
