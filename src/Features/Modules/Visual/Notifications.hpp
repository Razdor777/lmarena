#pragma once
#include <Features/FeatureManager.hpp>
#include <Features/Events/NotifyEvent.hpp>

// Notifications — плоские монохромные карточки в углу экрана (по умолчанию
// ПРАВЫЙ НИЖНИЙ). Стиль «распечатанной этикетки»: никаких цветных акцентов
// и значков-глифов — тип события написан текстом в маленькой рамке-теге
// ([ON] / [OFF] / [WARN] / [ERR] / [INFO]), сверху — светлая линейка,
// справа вверху — порядковый номер карточки. Палитра полностью серая:
// чёрная подложка, белый текст, серые подписи. Различия между событиями —
// только словами, как в строчках лога.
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

    // Что за событие — показывается тегом в рамке, одним словом.
    enum class Kind {
        On,    // [ON]   — модуль включён
        Off,   // [OFF]  — модуль выключён
        Warn,  // [WARN]
        Err,   // [ERR]
        Info,  // [INFO]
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
    // Одна карточка. Текст чистится от §-кодов, ширина и ширина тега
    // считаются один раз при первом кадре — рендер не аллоцирует строки.
    struct Entry {
        std::string title;      // заголовок (уже без §-кодов)
        std::string subtitle;   // подпись или пусто
        Kind        kind = Kind::Info;
        float       duration = 3.f;
        float       life = 0.f;   // секунд на экране
        float       width = 0.f;  // посчитана лениво на первом кадре
        float       titleW = 0.f;
        float       subtitleW = 0.f;
        float       tagW = 0.f;   // ширина тега [ON]/[WARN]/...
        int         seq = 0;      // порядковый номер (печать в углу карточки)
    };

    std::vector<Entry> mEntries;
    int mPushCounter = 0;

    void push(std::string title, Kind kind, float duration, std::string subtitle = {});
};
