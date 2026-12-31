#pragma once
#include <Features/FeatureManager.hpp>
#include <Features/Events/NotifyEvent.hpp>

//
// Notifications — карточки-строки в углу экрана.
//
// Стиль этой версии — «журнал»: почти чёрная строка с тонкой рамкой, слева
// колонка с порядковым номером события, отделённая волосяной линией, рядом
// маленький геометрический знак (квадрат / контур / ромб / штрихи — никаких
// галочек и крестиков), справа заголовок и подпись, внизу — линия времени.
// Палитра без зелёного и красного: фиалка, сталь, песок, пыльная роза.
//
// Всё намеренно дёшево: AddRectFilled / AddRect / AddCircleFilled / AddLine /
// AddText. Никакого блюра, теней-блюра, шиммера и прочего, что ело кадры.
// Тексты чистятся и меряются ОДИН раз при создании карточки, в кадре только
// рисование.
//
class Notifications : public ModuleBase<Notifications> {
public:
    enum class Position {
        TopRight,
        BottomRight,
    };

    // Тип события. Цвет и знак — из него.
    enum class Icon {
        Success,
        Disabled,
        Warning,
        Error,
        Info,
    };

    BoolSetting mShowOnToggle = BoolSetting("Show on toggle", "Show a notification when a module is toggled", true);
    BoolSetting mShowOnJoin = BoolSetting("Show on join", "Show a notification when you join a server", true);
    NumberSetting mDuration = NumberSetting("Duration", "How long toggle / join notifications stay on screen", 3.f, 1.f, 10.f, 0.5f);
    NumberSetting mMaxCards = NumberSetting("Max Cards", "How many cards can be on screen at once", 5.f, 1.f, 8.f, 1.f);
    EnumSettingT<Position> mPosition = EnumSettingT<Position>("Position", "Which corner the cards appear in", Position::BottomRight, "Top Right", "Bottom Right");

    Notifications() : ModuleBase("Notifications", "Shows notifications on module toggle and other events", ModuleCategory::Visual, 0, true) {
        addSettings(&mShowOnToggle, &mShowOnJoin, &mDuration, &mMaxCards, &mPosition);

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
    // Одна карточка. Всё, что можно посчитать заранее, считается один раз — в
    // момент появления карточки: в кадре ни строк, ни §-кодов, ни CalcTextSize.
    struct Entry {
        std::string title;
        std::string subtitle;
        Icon        icon = Icon::Info;
        float       duration = 3.f;
        float       life = 0.f;
        float       width = 0.f;
        float       titleW = 0.f;
        float       subtitleW = 0.f;
        int         seq = 0;      // порядковый номер строки журнала
        std::string num;          // он же строкой: «07»
    };

    std::vector<Entry> mEntries;

    void push(std::string title, Icon icon, float duration, std::string subtitle = {});
};
