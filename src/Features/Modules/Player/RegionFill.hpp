#pragma once

#include <Features/Modules/Player/SchematicBuilder.hpp>
#include <Features/Modules/Module.hpp>
#include <Features/Events/RenderEvent.hpp>
#include <Features/Events/BaseTickEvent.hpp>
#include <Features/Events/PacketOutEvent.hpp>
#include <Features/Events/PacketInEvent.hpp>

#include <atomic>
#include <mutex>

class ItemStack;

// RegionFill — заполнение области .spos1/.spos2 блоками из хотбара.
//
// Порядок работы: БЛИЖАЙШИЙ блок к игроку первым, дальше — по возрастанию
// дистанции от точки включения (очереди сортируются при старте). Раньше был
// фиксированный обход сверху вниз по координатам — модуль начинал с дальнего
// угла области, который выбрали .spos1/.spos2, а не от игрока.
//
// Пауза/возобновление (выкл → вкл): краши были из-за гонок между потоками —
// onDisable чистил очереди, пока тик/рендер их ещё читали, а onEnable
// регистрировал слушателей ДО валидации и при ошибке оставался полувключённым.
// Теперь: валидация до регистрации слушателей, все общие данные под одним
// recursive_mutex (пакеты внутри ломания/установки могут синхронно дёргать
// наши же хендлеры), onDisable идемпотентно сбрасывает ВСЁ состояние, каждый
// доступ к миру/инвентарю проверяет указатели. Повторное включение
// пересобирает очереди: уже очищенное пропускается как воздух, уже
// заполненное — как не-воздух, поэтому возобновление идёт с места остановки.
class RegionFill : public ModuleBase<RegionFill>
{
public:
    enum class State { Idle, Clearing, Filling };

    NumberSetting mDelay          = NumberSetting("Delay",         "ms between actions",   50.f,  0.f, 500.f, 5.f);
    NumberSetting mStepDistance   = NumberSetting("Step Distance", "TP step size",           8.f,  1.f,  12.f, 0.5f);
    BoolSetting   mClearFirst     = BoolSetting  ("Clear First",   "Break ALL blocks in region before filling", true);
    BoolSetting   mSilentAccept   = BoolSetting  ("Silent Accept", "Prevent rubber banding", true);
    BoolSetting   mShowSelection  = BoolSetting  ("Show Selection","Show selection box",     true);
    BoolSetting   mShowCurrent    = BoolSetting  ("Show Current Block", "Highlight the block being cleared/placed right now", true);
    BoolSetting   mShowProgress   = BoolSetting  ("Show Progress", "Show progress bar",      true);
    BoolSetting   mSwing          = BoolSetting  ("Swing",         "Swing animation",        false);
    BoolSetting   mMixedBlocks    = BoolSetting  ("Mixed Blocks",  "Use multiple block types from hotbar for a varied fill", false);
    BoolSetting   mDiverseOnly    = BoolSetting  ("Diverse Only",  "Only cycle DIFFERENT block types (skip duplicates)", false);
    BoolSetting   mAirPlace       = BoolSetting  ("Air Place",     "Allow placing blocks in mid-air without adjacent blocks", true);
    BoolSetting   mUseHeldSlot    = BoolSetting  ("Use Held Slot", "Always place with the slot selected when enabling (campfire, bed, cake...)", false);
    BoolSetting   mDebug          = BoolSetting  ("Debug",         "Print hotbar detection info to chat on enable", false);

    RegionFill() : ModuleBase("RegionFill", "Fill pos1-pos2 cube with hotbar blocks",
        ModuleCategory::Player, 0, false)
    {
        addSettings(
            &mDelay, &mStepDistance,
            &mClearFirst, &mSilentAccept,
            &mShowSelection, &mShowCurrent, &mShowProgress, &mSwing,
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

    // Всё ниже — под mMutex (recursive: пакеты, отправленные из тика,
    // синхронно проходят через наши PacketOut/In хендлеры).
    State mState = State::Idle;

    std::vector<glm::ivec3> mClearQueue;
    size_t mClearIndex = 0;

    std::vector<glm::ivec3> mFillQueue;
    size_t mFillIndex = 0;
    int    mFillPasses = 0; // полных проходов по очереди заполнения без успеха

    uint64_t mLastActionTime = 0;
    // Блок, над которым прямо сейчас идёт действие (ломаем/ставим) — ESP
    // рисует бокс ровно на нём, а не «где-то в области».
    glm::ivec3 mActionPos = {INT_MAX, INT_MAX, INT_MAX};
    uint64_t mActionAt = 0; // когда действие над mActionPos началось
    // Идущее ломание (Clearing): StartDestroy ушёл, тики честного времени
    // считаются в tickBreakAttempt, потом финиш пакетом и подтверждение.
    bool     mBreaking = false;    // попытка идёт (включая подтверждение)
    bool     mBreakFinished = false; // финиш ушёл — окно подтверждения 700 мс
    glm::ivec3 mBreakPos = {INT_MAX, INT_MAX, INT_MAX};
    int      mBreakFace = 1;
    int      mBreakToolSlot = -1;
    int      mBreakOldSlot = -1;
    glm::vec3 mBreakPlayerPos{};
    glm::vec3 mBreakStandPos{};
    int      mBreakTicks = 0;
    int      mBreakRequiredTicks = 0;
    uint64_t mBreakSawAirAt = 0;
    uint64_t mBreakRetryAt = 0;    // откат сервера: следующая попытка не раньше
    int      mBreakAttempts = 0;
    std::atomic<bool> mIsTPing{false};
    int      mHeldSlot       = -1;   // слот, выбранный при включении

    glm::vec3              mRots           = {0, 0, 0};
    std::vector<glm::vec3> mPacketPositions;
    uint64_t               mLastPathTime   = 0;
    mutable std::recursive_mutex mMutex;

    int      mBlocksCleared = 0;
    int      mBlocksPlaced  = 0;
    int      mTotalToClear  = 0;
    int      mTotalToFill   = 0;
    uint64_t mStartTime     = 0;
    uint64_t mLastNoBlocksWarn = 0;

    static constexpr int64_t kMaxVolume = 8000000; // защита от случайного .spos на весь мир

    void onEnable()  override;
    void onDisable() override;
    void onBaseTickEvent(BaseTickEvent& event);
    void onPacketOutEvent(PacketOutEvent& event);
    void onPacketInEvent(PacketInEvent& event);
    void onRenderEvent(RenderEvent& event);

    std::shared_ptr<class MovePlayerPacket> createPacketForPos(glm::vec3 pos);
    void straightLineTP(glm::vec3 from, glm::vec3 to, bool saveForRender);

    // Ломание блока: пакетная цепочка рабочей версии (телепорт к блоку,
    // лучший инструмент, StartDestroy ... StopDestroy+Destroy-транзакция,
    // инструмент назад, телепорт домой), но старт и финиш разделены
    // честным временем ломания — инстант-цепочка в один тик сервер теперь
    // откатывает (блок «сломан» только локально). Индекс очереди и счётчик
    // двигаются лишь после подтверждения: блок после финиша остался
    // воздухом 700 мс. Откат — повтор с паузой 450 мс, до 3 попыток.
    bool beginBreakAttempt(glm::ivec3 pos, Actor* player);
    bool finishBreakPackets(Actor* player);
    void abortBreakPackets(Actor* player);
    void tickBreakAttempt(Actor* player, uint64_t now);
    bool placeAnyBlockAtPos(glm::ivec3 pos, Actor* player);
    bool isPlaceableBlock(ItemStack* stack);
    int  findAnyPlaceableSlot();
    int  findMixedSlot();
    void dumpHotbar();

    bool        hasValidSelection();
    glm::ivec3  getSelectionMin();
    glm::ivec3  getSelectionMax();
    // Очереди от БЛИЖАЙШЕГО к игроку блока (точка на момент включения).
    void        buildQueues();
    bool        isAirAt(glm::ivec3 pos);
    // Сброс всего состояния (вызывается из onDisable под мьютексом).
    void        resetState();

    void renderSelection();
    void renderCurrentBlock();
    void renderProgress();

    std::string getSettingDisplay() override {
        std::lock_guard<std::recursive_mutex> lk(mMutex);
        switch (mState) {
            case State::Idle:     return "Idle";
            case State::Clearing: return fmt::format("Clear {}/{}", mClearIndex, mTotalToClear);
            case State::Filling:  return fmt::format("Fill {}/{}", mBlocksPlaced, mTotalToFill);
            default:              return "";
        }
    }
};
