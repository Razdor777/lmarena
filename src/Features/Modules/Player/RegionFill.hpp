#pragma once

#include <Features/Modules/Player/SchematicBuilder.hpp>
#include <Features/Modules/Module.hpp>
#include <Features/Events/RenderEvent.hpp>
#include <Features/Events/BaseTickEvent.hpp>
#include <Features/Events/PacketOutEvent.hpp>
#include <Features/Events/PacketInEvent.hpp>

class ItemStack;

//
// RegionFill — заливает куб pos1..pos2 блоками из хотбара (и по желанию
// сначала вычищает его).
//
// Что изменилось в этой версии:
//   • порядок работы — «от ближайшего ко мне»: и при вычистке, и при заливке
//     каждый следующий блок берётся тот, что ближе всего к игроку СЕЙЧАС,
//     а не сверху-вниз по фиксированному списку. Обойти это можно
//     настройкой Nearest First (тогда работает старый порядок);
//   • телепорт-цепочка больше не может «улететь» в миллионы пакетов: длина
//     цепочки ограничена, шаг автоматически укрупняется на больших
//     расстояниях. Именно это чаще всего и вешало/роняло игру, когда после
//     паузы игрок оказывался далеко от региона (или в другом мире);
//   • всё, что берётся из игры (игрок, инвентарь, мир, блок, слот), проверяется
//     на nullptr и на диапазон — включение/выключение туда-сюда больше не
//     должно падать;
//   • состояние (очереди, индексы, счётчики, таймеры) полностью сбрасывается и
//     при включении, и при выключении, поэтому «пауза -> продолжить» стартует
//     с чистого листа, а не с мусора прошлой сессии;
//   • смена мира/измерения (или перезаход) посреди работы — аккуратная
//     остановка с сообщением в чат вместо падения.
//
class RegionFill : public ModuleBase<RegionFill>
{
public:
    enum class State { Idle, Clearing, Filling };

    NumberSetting mDelay          = NumberSetting("Delay",          "ms between actions",   50.f,  0.f, 500.f, 5.f);
    NumberSetting mStepDistance   = NumberSetting("Step Distance",  "TP step size",          8.f,  1.f,  12.f, 0.5f);
    BoolSetting   mNearestFirst   = BoolSetting  ("Nearest First",  "Start from the block closest to you and keep going outwards", true);
    BoolSetting   mClearFirst     = BoolSetting  ("Clear First",    "Break ALL blocks in region before filling", true);
    BoolSetting   mSilentAccept   = BoolSetting  ("Silent Accept",  "Prevent rubber banding", true);
    BoolSetting   mShowSelection  = BoolSetting  ("Show Selection", "Show selection box",     true);
    BoolSetting   mShowProgress   = BoolSetting  ("Show Progress",  "Show progress bar",      true);
    BoolSetting   mSwing          = BoolSetting  ("Swing",          "Swing animation",        false);
    BoolSetting   mMixedBlocks    = BoolSetting  ("Mixed Blocks",   "Use multiple block types from hotbar for a varied fill", false);
    BoolSetting   mDiverseOnly    = BoolSetting  ("Diverse Only",   "Only cycle DIFFERENT block types (skip duplicates)", false);
    BoolSetting   mAirPlace       = BoolSetting  ("Air Place",      "Allow placing blocks in mid-air without adjacent blocks", true);
    BoolSetting   mUseHeldSlot    = BoolSetting  ("Use Held Slot",  "Always place with the slot selected when enabling (campfire, bed, cake...)", false);
    BoolSetting   mDebug          = BoolSetting  ("Debug",          "Print hotbar detection info to chat on enable", false);

    RegionFill() : ModuleBase("RegionFill", "Fill pos1-pos2 cube with hotbar blocks",
        ModuleCategory::Player, 0, false)
    {
        addSettings(
            &mDelay, &mStepDistance, &mNearestFirst,
            &mClearFirst, &mSilentAccept,
            &mShowSelection, &mShowProgress, &mSwing,
            &mMixedBlocks, &mDiverseOnly,
            &mAirPlace,
            &mUseHeldSlot, &mDebug
        );
        VISIBILITY_CONDITION(mDiverseOnly, mMixedBlocks.mValue == true);
        mNames = {
            {Lowercase,       "regionfill"},
            {LowercaseSpaced, "region fill"},
            {Normal,          "RegionFill"},
            {NormalSpaced,    "Region Fill"}
        };
    }

    // ===== пределы, без настроек =====
    // Больше этого объёма не берём: очередь на миллионы блоков — это гигабайты
    // памяти и гарантированный краш.
    static constexpr int   kMaxVolume      = 250000;
    // Сколько телепорт-пакетов максимум на одну цепочку (перелёт + возврат).
    static constexpr int   kMaxTPPackets    = 96;
    // Сколько кандидатов просматриваем в поиске ближайшего блока за один шаг.
    static constexpr size_t kNearestScan    = 8192;

    State mState = State::Idle;

    std::vector<glm::ivec3> mClearQueue;
    size_t mClearIndex = 0;

    std::vector<glm::ivec3> mFillQueue;
    size_t mFillIndex = 0;

    uint64_t mLastActionTime = 0;
    bool     mIsTPing        = false;
    int      mHeldSlot       = -1;   // слот, выбранный при включении

    glm::vec3              mRots           = {0, 0, 0};
    std::vector<glm::vec3> mPacketPositions;
    uint64_t               mLastPathTime   = 0;
    std::mutex             mMutex;

    int      mBlocksCleared = 0;
    int      mBlocksPlaced  = 0;
    int      mTotalToClear  = 0;
    int      mTotalToFill   = 0;
    int      mPassPlaced    = 0;   // поставлено за текущий проход по очереди
    uint64_t mStartTime     = 0;
    uint64_t mLastNoBlocksWarn = 0;

    // Мир, в котором начинали: сменился — аккуратно останавливаемся.
    void*    mWorldSource = nullptr;
    bool     mAbortPending = false;
    std::string mAbortReason;

    void onEnable()  override;
    void onDisable() override;
    void onBaseTickEvent(BaseTickEvent& event);
    void onPacketOutEvent(PacketOutEvent& event);
    void onPacketInEvent(PacketInEvent& event);
    void onRenderEvent(RenderEvent& event);

    void resetState(bool clearQueues);

    std::shared_ptr<class MovePlayerPacket> createPacketForPos(glm::vec3 pos, bool onGround = true);
    void straightLineTP(glm::vec3 from, glm::vec3 to, bool saveForRender);

    void breakBlockAtPos(glm::ivec3 pos, Actor* player, class BlockSource* source);
    bool placeAnyBlockAtPos(glm::ivec3 pos, Actor* player, class BlockSource* source);
    bool isPlaceableBlock(ItemStack* stack);
    int  findAnyPlaceableSlot();
    int  findMixedSlot();
    void dumpHotbar();

    bool        hasValidSelection();
    glm::ivec3  getSelectionMin();
    glm::ivec3  getSelectionMax();
    bool        buildQueues();
    void        takeNearest(std::vector<glm::ivec3>& queue, size_t from, const glm::vec3& pos);
    void        requestAbort(const std::string& reason);

    void renderSelection();
    void renderProgress();

    std::string getSettingDisplay() override {
        switch (mState) {
            case State::Idle:     return "Idle";
            case State::Clearing: return fmt::format("Clear {}/{}", mClearIndex, mTotalToClear);
            case State::Filling:  return fmt::format("Fill {}/{}{}", mBlocksPlaced, mTotalToFill,
                                                     mNearestFirst.mValue ? " ^" : "");
            default:              return "";
        }
    }
};
