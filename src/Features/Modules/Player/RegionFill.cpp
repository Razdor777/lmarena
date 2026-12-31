#include "RegionFill.hpp"

#include <Features/FeatureManager.hpp>
#include <SDK/Minecraft/ClientInstance.hpp>
#include <SDK/Minecraft/Actor/Actor.hpp>
#include <SDK/Minecraft/Actor/GameMode.hpp>
#include <SDK/Minecraft/World/BlockSource.hpp>
#include <SDK/Minecraft/World/Block.hpp>
#include <SDK/Minecraft/World/BlockLegacy.hpp>
#include <SDK/Minecraft/World/Level.hpp>
#include <SDK/Minecraft/Inventory/PlayerInventory.hpp>
#include <SDK/Minecraft/Inventory/Item.hpp>
#include <SDK/Minecraft/Inventory/ItemStack.hpp>
#include <SDK/Minecraft/Inventory/NetworkItemStackDescriptor.hpp>
#include <SDK/Minecraft/Network/MinecraftPackets.hpp>
#include <SDK/Minecraft/Network/LoopbackPacketSender.hpp>
#include <SDK/Minecraft/Network/Packets/MovePlayerPacket.hpp>
#include <SDK/Minecraft/Network/Packets/PlayerActionPacket.hpp>
#include <SDK/Minecraft/Network/Packets/InventoryTransactionPacket.hpp>
#include <SDK/Minecraft/Network/Packets/MobEquipmentPacket.hpp>
#include <Utils/GameUtils/ItemUtils.hpp>
#include <Utils/GameUtils/PacketUtils.hpp>
#include <Utils/GameUtils/ChatUtils.hpp>
#include <Utils/MiscUtils/BlockUtils.hpp>
#include <Utils/MiscUtils/MathUtils.hpp>
#include <Utils/MiscUtils/RenderUtils.hpp>
#include <Utils/MiscUtils/ColorUtils.hpp>
#include <Utils/StringUtils.hpp>
#include <algorithm>
#include <cmath>

// =========================================================
// ДЕТЕКЦИЯ "ЭТИМ ПРЕДМЕТОМ МОЖНО ПОСТАВИТЬ БЛОК"
// У костра, кровати, торта, дверей, табличек и т.п. ItemStack::mBlock == nullptr
// (это не BlockItem), поэтому нужна проверка по имени.
// =========================================================
namespace
{
    const std::vector<std::string> kBlockPlacingItems = {
        "campfire", "soul_campfire",
        "bed", "cake", "door", "sign", "hanging_sign",
        "kelp", "sugar_cane", "reeds", "nether_wart", "flower_pot",
        "hopper", "brewing_stand", "cauldron", "repeater", "comparator",
        "frame", "glow_frame", "skull", "chain", "banner", "bamboo",
        "candle", "lantern", "soul_lantern", "scaffolding",
        "lily_pad", "waterlily", "redstone", "string", "seagrass", "nether_sprouts",
    };

    std::string normalizeName(std::string n)
    {
        n = StringUtils::toLower(n);
        if (n.rfind("item.", 0) == 0) n = n.substr(5);
        else if (n.rfind("tile.", 0) == 0) n = n.substr(5);
        if (n.size() > 5 && n.compare(n.size() - 5, 5, ".name") == 0) n = n.substr(0, n.size() - 5);
        size_t c = n.find(':');
        if (c != std::string::npos) n = n.substr(c + 1);
        return n;
    }

    std::string getStackName(ItemStack* stack)
    {
        if (!stack || !stack->mItem) return "";
        Item* item = stack->getItem();
        if (!item) return "";

        std::string name;
        TRY_CALL([&]() { name = item->mName; });

        if (stack->mBlock)
        {
            BlockLegacy* bl = stack->mBlock->toLegacy();
            if (bl)
            {
                std::string bn;
                TRY_CALL([&]() { bn = bl->mName; });
                if (!bn.empty()) name = bn;
            }
        }
        return normalizeName(name);
    }

    bool nameIsPlaceable(const std::string& n)
    {
        if (n.empty()) return false;
        for (const auto& p : kBlockPlacingItems)
        {
            if (n == p) return true;
            std::string suffix = "_" + p;
            if (n.size() > suffix.size() &&
                n.compare(n.size() - suffix.size(), suffix.size(), suffix) == 0)
                return true;
        }
        return false;
    }

    bool isBlockPlacingItem(ItemStack* stack)
    {
        if (!stack || !stack->mItem || stack->mCount <= 0) return false;
        Item* item = stack->getItem();
        if (!item) return false;

        // 1) Обычный блок
        if (stack->mBlock)
        {
            BlockLegacy* bl = stack->mBlock->toLegacy();
            if (bl && !bl->isAir()) return true;
        }

        // 2) Инструменты / броня / всё с прочностью — точно не блоки
        if (item->getItemType() != SItemType::None) return false;
        if (stack->hasDurability()) return false;

        // 3) Известный предмет, ставящий блок (костёр и т.д.)
        return nameIsPlaceable(getStackName(stack));
    }
}

// =========================================================
// ENABLE / DISABLE
// Порядок в onEnable важен: сначала валидация и сборка очередей, слушатели —
// в самом конце. Раньше слушатели регистрировались первыми, и при ошибке
// (нет .spos1/.spos2, не в мире, нет блоков) модуль оставался «полувключённым»:
// setEnabled(false) только ставил mWantedState, а onDisable вызывался следующим
// ClientTick — за это время тик/рендер успевали дёрнуть полуинициализированное
// состояние. Плюс onDisable раньше не сбрасывал индексы/тоталы: повторное
// включение после паузы стартовало с чужими счётчиками.
// =========================================================

void RegionFill::onEnable()
{
    std::lock_guard<std::recursive_mutex> lk(mMutex);

    // Свежий старт в любом случае: счётчики/индексы не должны переживать прошлое
    // включение (это и была пауза → краш при повторном включении).
    resetState();

    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) {
        ChatUtils::displayClientMessage("§cYou must be in a world!");
        setEnabled(false);
        return;
    }

    if (!hasValidSelection()) {
        ChatUtils::displayClientMessage("§cSet pos1 and pos2 first! (.spos1 / .spos2)");
        setEnabled(false);
        return;
    }

    glm::ivec3 mn = getSelectionMin();
    glm::ivec3 mx = getSelectionMax();
    glm::ivec3 sz = mx - mn + glm::ivec3(1);
    int64_t volume = static_cast<int64_t>(sz.x) * sz.y * sz.z;
    if (volume > kMaxVolume) {
        ChatUtils::displayClientMessage(
            "§cRegionFill: область §f{} §cблоков — слишком большая (лимит {}). Уменьши выделение.",
            volume, kMaxVolume);
        setEnabled(false);
        return;
    }

    if (auto supplies = player->getSupplies())
        mHeldSlot = supplies->mSelectedSlot;
    else
        mHeldSlot = -1;

    if (mDebug.mValue) dumpHotbar();

    if (auto rot = player->getActorRotationComponent())
        mRots = {rot->mPitch, rot->mYaw, rot->mYaw};

    mStartTime = NOW;
    buildQueues();

    if (mClearFirst.mValue && !mClearQueue.empty()) {
        ChatUtils::displayClientMessage(
            "§eRegionFill: §f{}x{}x{} §e(§f{} §evolume) §7— от ближайшего к тебе блока",
            sz.x, sz.y, sz.z, volume);
        ChatUtils::displayClientMessage(
            "§eClearing §f{} §eblocks, then filling §f{}", mTotalToClear, mTotalToFill);
        if (findAnyPlaceableSlot() == -1)
            ChatUtils::displayClientMessage("§7(no placeable blocks in hotbar yet — add some before clearing finishes)");
        mState = State::Clearing;
    } else {
        if (findAnyPlaceableSlot() == -1) {
            ChatUtils::displayClientMessage("§cNo placeable blocks in hotbar!");
            ChatUtils::displayClientMessage("§7Tip: enable §fUse Held Slot §7or §fDebug §7to see what the module detects.");
            resetState();
            setEnabled(false);
            return;
        }
        ChatUtils::displayClientMessage(
            "§aRegionFill: §f{}x{}x{} §a— filling §f{} §ablocks §7(от ближайшего к тебе)",
            sz.x, sz.y, sz.z, mTotalToFill);
        mState = State::Filling;
    }

    // Слушатели — последними, когда состояние уже валидно.
    gFeatureManager->mDispatcher->listen<BaseTickEvent,  &RegionFill::onBaseTickEvent>(this);
    gFeatureManager->mDispatcher->listen<PacketOutEvent, &RegionFill::onPacketOutEvent,
        nes::event_priority::ABSOLUTE_LAST>(this);
    gFeatureManager->mDispatcher->listen<PacketInEvent,  &RegionFill::onPacketInEvent>(this);
    gFeatureManager->mDispatcher->listen<RenderEvent,    &RegionFill::onRenderEvent>(this);
}

void RegionFill::onDisable()
{
    // Сначала отписываемся (новые события не придут), потом под мьютексом
    // сбрасываем всё. Событие, уже летящее в наш хендлер, дождётся мьютекса и
    // увидит State::Idle / пустые очереди — крашиться не на чем.
    gFeatureManager->mDispatcher->deafen<BaseTickEvent,  &RegionFill::onBaseTickEvent>(this);
    gFeatureManager->mDispatcher->deafen<PacketOutEvent, &RegionFill::onPacketOutEvent>(this);
    gFeatureManager->mDispatcher->deafen<PacketInEvent,  &RegionFill::onPacketInEvent>(this);
    gFeatureManager->mDispatcher->deafen<RenderEvent,    &RegionFill::onRenderEvent>(this);

    std::lock_guard<std::recursive_mutex> lk(mMutex);

    if (mState != State::Idle && mStartTime > 0) {
        uint64_t elapsed = (NOW - mStartTime) / 1000;
        ChatUtils::displayClientMessage(
            "§eStopped: §f{} §eplaced, §f{} §ecleared in §f{}s",
            mBlocksPlaced, mBlocksCleared, elapsed);
    }

    // Идёт незавершённое ломание — стопаем его пакетом и возвращаем слот,
    // иначе сервер продолжает держать нас в состоянии «ломаю этот блок».
    if (mBreaking && !mBreakFinished) {
        if (auto* ci = ClientInstance::get())
            if (auto* pp = ci->getLocalPlayer())
                abortBreakPackets(pp);
    }

    resetState();
}

void RegionFill::resetState()
{
    // Вызывается под mMutex из onEnable/onDisable.
    mState       = State::Idle;
    mClearQueue.clear();
    mFillQueue.clear();
    mClearIndex  = 0;
    mFillIndex   = 0;
    mFillPasses  = 0;
    mBlocksCleared = 0;
    mBlocksPlaced  = 0;
    mTotalToClear  = 0;
    mTotalToFill   = 0;
    mStartTime     = 0;
    mLastActionTime = 0;
    mActionPos     = {INT_MAX, INT_MAX, INT_MAX};
    mActionAt      = 0;
    mBreaking      = false;
    mBreakFinished = false;
    mBreakPos      = {INT_MAX, INT_MAX, INT_MAX};
    mBreakFace     = 1;
    mBreakToolSlot = -1;
    mBreakOldSlot  = -1;
    mBreakPlayerPos = {};
    mBreakStandPos  = {};
    mBreakTicks    = 0;
    mBreakRequiredTicks = 0;
    mBreakSawAirAt = 0;
    mBreakRetryAt  = 0;
    mBreakAttempts = 0;
    mLastNoBlocksWarn = 0;
    mIsTPing.store(false);
    mPacketPositions.clear();
    mLastPathTime = 0;
}

// =========================================================
// SELECTION
// =========================================================

bool RegionFill::hasValidSelection()
{
    return SchematicBuilder::sPos1Set && SchematicBuilder::sPos2Set;
}

glm::ivec3 RegionFill::getSelectionMin()
{
    return glm::ivec3(
        std::min(SchematicBuilder::sPos1.x, SchematicBuilder::sPos2.x),
        std::min(SchematicBuilder::sPos1.y, SchematicBuilder::sPos2.y),
        std::min(SchematicBuilder::sPos1.z, SchematicBuilder::sPos2.z));
}

glm::ivec3 RegionFill::getSelectionMax()
{
    return glm::ivec3(
        std::max(SchematicBuilder::sPos1.x, SchematicBuilder::sPos2.x),
        std::max(SchematicBuilder::sPos1.y, SchematicBuilder::sPos2.y),
        std::max(SchematicBuilder::sPos1.z, SchematicBuilder::sPos2.z));
}

// =========================================================
// BUILD QUEUES — от ближайшего к игроку блока
// Раньше: y сверху вниз, потом x, потом z — модуль шёл с дальнего угла
// области. Теперь обе очереди сортируются по возрастанию дистанции от
// игрока в момент включения: сначала ближайший блок, затем следующий и т.д.
// (игрок после каждого действия телепортируется на своё место, поэтому
// статичная сортировка от точки старта == «всегда ближайший оставшийся»).
// =========================================================

bool RegionFill::isAirAt(glm::ivec3 pos)
{
    bool air = true;
    TRY_CALL([&]() {
        auto source = ClientInstance::get()->getBlockSource();
        if (!source) return;
        Block* block = source->getBlock(pos.x, pos.y, pos.z);
        air = (!block || !block->mLegacy || block->mLegacy->isAir());
    });
    return air;
}

void RegionFill::buildQueues()
{
    mClearQueue.clear();
    mFillQueue.clear();

    auto ci = ClientInstance::get();
    auto player = ci ? ci->getLocalPlayer() : nullptr;
    if (!ci) return;

    glm::vec3 origin(0.f);
    if (player && player->getPos()) origin = *player->getPos();

    glm::ivec3 mn = getSelectionMin();
    glm::ivec3 mx = getSelectionMax();

    // Дистанция пишется один раз при сборе — компаратор её не пересчитывает.
    std::vector<std::pair<float, glm::ivec3>> clearList;
    std::vector<std::pair<float, glm::ivec3>> fillList;
    fillList.reserve(1024);

    for (int y = mn.y; y <= mx.y; y++)
    for (int x = mn.x; x <= mx.x; x++)
    for (int z = mn.z; z <= mx.z; z++)
    {
        glm::ivec3 pos(x, y, z);
        glm::vec3 center = glm::vec3(pos) + glm::vec3(0.5f);
        float d2 = glm::distance(origin, center);
        d2 *= d2;

        fillList.emplace_back(d2, pos);
        if (mClearFirst.mValue && !isAirAt(pos))
            clearList.emplace_back(d2, pos);
    }

    auto byClosest = [](const std::pair<float, glm::ivec3>& a,
                        const std::pair<float, glm::ivec3>& b) {
        if (a.first != b.first) return a.first < b.first;
        if (a.second.y != b.second.y) return a.second.y < b.second.y;
        if (a.second.x != b.second.x) return a.second.x < b.second.x;
        return a.second.z < b.second.z;
    };
    std::sort(clearList.begin(), clearList.end(), byClosest);
    std::sort(fillList.begin(), fillList.end(), byClosest);

    mClearQueue.reserve(clearList.size());
    for (auto& e : clearList) mClearQueue.push_back(e.second);
    mFillQueue.reserve(fillList.size());
    for (auto& e : fillList) mFillQueue.push_back(e.second);

    mTotalToClear = static_cast<int>(mClearQueue.size());
    mTotalToFill  = static_cast<int>(mFillQueue.size());
    mClearIndex   = 0;
    mFillIndex    = 0;
    mFillPasses   = 0;
}

// =========================================================
// HOTBAR
// =========================================================

bool RegionFill::isPlaceableBlock(ItemStack* stack)
{
    return isBlockPlacingItem(stack);
}

void RegionFill::dumpHotbar()
{
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return;
    auto supplies = player->getSupplies();
    if (!supplies) return;
    auto container = supplies->getContainer();
    if (!container) return;

    ChatUtils::displayClientMessage("§e--- RegionFill hotbar dump (selected = {}) ---", supplies->mSelectedSlot);
    for (int i = 0; i < 9; i++)
    {
        ItemStack* s = container->getItem(i);
        if (!s || !s->mItem) {
            ChatUtils::displayClientMessage("§7[{}] empty", i);
            continue;
        }
        ChatUtils::displayClientMessage("§7[{}] §f{} §7x{} mBlock={} id={} -> {}",
            i, getStackName(s), (int)s->mCount,
            s->mBlock ? "§ayes§7" : "§cnull§7",
            (int)s->getItem()->mItemId,
            isBlockPlacingItem(s) ? "§aPLACEABLE" : "§cno");
    }
}

int RegionFill::findAnyPlaceableSlot()
{
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return -1;
    auto supplies = player->getSupplies();
    if (!supplies) return -1;
    auto container = supplies->getContainer();
    if (!container) return -1;

    // Режим "Use Held Slot": доверяем игроку — ставим тем, что было в руке
    if (mUseHeldSlot.mValue)
    {
        if (mHeldSlot < 0 || mHeldSlot > 8) return -1;
        ItemStack* s = container->getItem(mHeldSlot);
        if (s && s->mItem && s->mCount > 0) return mHeldSlot;
        return -1;
    }

    for (int i = 0; i < 9; i++)
        if (isPlaceableBlock(container->getItem(i))) return i;
    return -1;
}

int RegionFill::findMixedSlot()
{
    if (mUseHeldSlot.mValue) return findAnyPlaceableSlot();

    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return findAnyPlaceableSlot();
    auto supplies = player->getSupplies();
    if (!supplies) return findAnyPlaceableSlot();
    auto container = supplies->getContainer();
    if (!container) return findAnyPlaceableSlot();

    std::vector<int> slots;
    std::vector<std::string> seenNames;

    for (int i = 0; i < 9; i++) {
        ItemStack* stack = container->getItem(i);
        if (!isPlaceableBlock(stack)) continue;

        if (mDiverseOnly.mValue) {
            std::string blockName = getStackName(stack);
            bool duplicate = false;
            for (const auto& n : seenNames)
                if (n == blockName) { duplicate = true; break; }
            if (duplicate) continue;
            seenNames.push_back(blockName);
        }
        slots.push_back(i);
    }

    if (slots.empty()) return -1;
    return slots[rand() % (int)slots.size()];
}

// =========================================================
// TP
// =========================================================

std::shared_ptr<MovePlayerPacket> RegionFill::createPacketForPos(glm::vec3 pos)
{
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return nullptr;
    auto pkt = MinecraftPackets::createPacket<MovePlayerPacket>();
    if (!pkt) return nullptr;
    pkt->mPos              = pos;
    pkt->mPlayerID         = player->getRuntimeID();
    pkt->mRot              = {mRots.x, mRots.y};
    pkt->mYHeadRot         = mRots.z;
    pkt->mResetPosition    = PositionMode::Teleport;
    pkt->mOnGround         = true;
    pkt->mRidingID         = -1;
    pkt->mCause            = TeleportationCause::Unknown;
    pkt->mSourceEntityType = ActorType::Player;
    pkt->mTick             = 0;
    return pkt;
}

void RegionFill::straightLineTP(glm::vec3 from, glm::vec3 to, bool saveForRender)
{
    auto ci = ClientInstance::get();
    if (!ci) return;
    auto sender = ci->getPacketSender();
    if (!sender) return;

    float step = mStepDistance.mValue;
    if (step < 0.1f) step = 0.1f;
    float dist = glm::length(to - from);

    if (dist < 0.01f) {
        auto pkt = createPacketForPos(to);
        if (pkt) sender->sendToServer(pkt.get());
        return;
    }

    glm::vec3              dir = glm::normalize(to - from);
    glm::vec3              cur = from;
    std::vector<glm::vec3> positions;

    while (glm::distance(cur, to) > step) {
        cur += dir * step;
        positions.push_back(cur);
        auto pkt = createPacketForPos(cur);
        if (pkt) sender->sendToServer(pkt.get());
    }
    positions.push_back(to);
    {
        auto pkt = createPacketForPos(to);
        if (pkt) sender->sendToServer(pkt.get());
    }

    if (saveForRender) {
        // Вызывается из-под mMutex (тик) — отдельный лок не нужен.
        mPacketPositions = std::move(positions);
        mLastPathTime    = NOW;
    }
}

// =========================================================
// BREAK BLOCK
// =========================================================

// =========================================================
// BREAK BLOCK — пакетная цепочка из рабочей версии, но растянутая по
// честному времени ломания (та же цепочка, что у рабочего OreMiner):
//   телепорт-цепочкой к блоку -> лучший инструмент -> StartDestroy ->
//   РЕАЛЬНОЕ время по скорости игры -> StopDestroy + Destroy-транзакция
//   (поля в точности как в рабочей версии) -> инструмент назад ->
//   локальное предсказание -> телепорт домой.
// Инстант-вариант (Start+Stop+Destroy в одном тике) сервер теперь
// откатывает: блок гас локально, возвращался на сервере, а очередь уже
// ушла дальше — со стороны выглядело как «ничего не ломает». Теперь блок
// засчитывается только после окна подтверждения; откат — повтор.
// =========================================================

bool RegionFill::beginBreakAttempt(glm::ivec3 pos, Actor* player)
{
    if (!player || !player->getPos()) return false;

    auto ci = ClientInstance::get();
    if (!ci) return false;
    auto sender = ci->getPacketSender();
    auto source = ci->getBlockSource();
    if (!sender || !source) return false;

    Block* block = nullptr;
    TRY_CALL([&]() { block = source->getBlock(pos); });
    if (!block || !block->mLegacy || block->mLegacy->isAir()) return false;

    int face = BlockUtils::getExposedFace(pos);
    if (face == -1) face = 1;

    auto supplies  = player->getSupplies();
    auto container = supplies ? supplies->getContainer() : nullptr;
    if (!supplies || !container) return false;

    int oldSlot  = supplies->mSelectedSlot;
    int bestTool = ItemUtils::getBestBreakingTool(block, false);
    if (bestTool < 0 || bestTool > 35) bestTool = oldSlot;
    ItemStack* toolStack = (bestTool >= 0 && bestTool < 36) ? container->getItem(bestTool) : nullptr;
    if (!toolStack || !toolStack->mItem) {
        toolStack = container->getItem(oldSlot);
        if (!toolStack || !toolStack->mItem) return false;
        bestTool = oldSlot;
    }

    float rate = ItemUtils::getDestroySpeed(bestTool, block);
    if (!(rate > 0.f)) rate = 0.01f;
    if (rate > 1.f) rate = 1.f;
    const int requiredTicks = std::max(3, static_cast<int>(std::ceil(1.0f / rate)) + 2);

    glm::vec3 playerPos = *player->getPos();
    glm::vec3 standPos  = glm::vec3(pos.x + 0.5f, pos.y + 2.62f, pos.z + 0.5f);

    mIsTPing.store(true);
    straightLineTP(playerPos, standPos, true);

    if (bestTool != oldSlot) {
        auto eq = PacketUtils::createMobEquipmentPacket(bestTool);
        if (eq) sender->sendToServer(eq.get());
    }

    if (mSwing.mValue) player->swing();

    {
        auto pkt = MinecraftPackets::createPacket<PlayerActionPacket>();
        if (pkt) {
            pkt->mPos        = pos;
            pkt->mResultPos  = pos;
            pkt->mFace       = face;
            pkt->mAction     = static_cast<PlayerActionType>(0);
            pkt->mRuntimeId  = player->getRuntimeID();
            pkt->mtIsFromServerPlayerMovementSystem = false;
            sender->sendToServer(pkt.get());
        }
    }

    mBreaking           = true;
    mBreakFinished      = false;
    mBreakPos           = pos;
    mBreakFace          = face;
    mBreakToolSlot      = bestTool;
    mBreakOldSlot       = oldSlot;
    mBreakPlayerPos     = playerPos;
    mBreakStandPos      = standPos;
    mBreakTicks         = 0;
    mBreakRequiredTicks = requiredTicks;
    mBreakSawAirAt      = 0;
    mBreakRetryAt       = 0;
    ++mBreakAttempts;
    mActionPos = pos;
    mActionAt  = NOW;
    return true;
}

bool RegionFill::finishBreakPackets(Actor* player)
{
    if (!player || !player->getPos()) return false;

    auto ci = ClientInstance::get();
    if (!ci) return false;
    auto sender = ci->getPacketSender();
    if (!sender) return false;

    auto supplies  = player->getSupplies();
    auto container = supplies ? supplies->getContainer() : nullptr;
    if (!container || mBreakToolSlot < 0 || mBreakToolSlot > 35) return false;
    ItemStack* toolStack = container->getItem(mBreakToolSlot);
    if (!toolStack || !toolStack->mItem || toolStack->mCount <= 0) return false;

    {
        auto pkt = MinecraftPackets::createPacket<PlayerActionPacket>();
        if (!pkt) return false;
        pkt->mPos        = mBreakPos;
        pkt->mResultPos  = mBreakPos;
        pkt->mFace       = mBreakFace;
        pkt->mAction     = PlayerActionType::StopDestroyBlock;
        pkt->mRuntimeId  = player->getRuntimeID();
        pkt->mtIsFromServerPlayerMovementSystem = false;
        sender->sendToServer(pkt.get());
    }
    {
        auto txn = MinecraftPackets::createPacket<InventoryTransactionPacket>();
        if (!txn) return false;
        auto cit = std::make_unique<ItemUseInventoryTransaction>();
        cit->mActionType           = ItemUseInventoryTransaction::ActionType::Destroy;
        cit->mSlot                 = mBreakToolSlot;
        cit->mItemInHand           = NetworkItemStackDescriptor(*toolStack);
        cit->mBlockPos             = mBreakPos;
        cit->mFace                 = mBreakFace;
        cit->mTargetBlockRuntimeId = 0;
        cit->mPlayerPos            = mBreakStandPos;
        cit->mClickPos             = {0.5f, 1.0f, 0.5f};
        txn->mTransaction = std::move(cit);
        sender->sendToServer(txn.get());
    }

    if (mBreakToolSlot != mBreakOldSlot) {
        auto eq = PacketUtils::createMobEquipmentPacket(mBreakOldSlot);
        if (eq) sender->sendToServer(eq.get());
    }

    TRY_CALL([&]() { BlockUtils::clearBlock(mBreakPos); });

    straightLineTP(mBreakStandPos, mBreakPlayerPos, false);
    mIsTPing.store(false);
    return true;
}

// Прервать текущую попытку без финиша: StopDestroy пакетом, инструмент
// назад, телепорт домой. Используется при внешнем уходе блока, неудаче
// отправки финиша и при выключении модуля на ходу.
void RegionFill::abortBreakPackets(Actor* player)
{
    if (!mBreaking || !player) return;

    auto ci = ClientInstance::get();
    auto sender = ci ? ci->getPacketSender() : nullptr;
    if (sender && mBreakPos.x != INT_MAX) {
        auto pkt = MinecraftPackets::createPacket<PlayerActionPacket>();
        if (pkt) {
            pkt->mPos        = mBreakPos;
            pkt->mResultPos  = mBreakPos;
            pkt->mFace       = mBreakFace;
            pkt->mAction     = PlayerActionType::StopDestroyBlock;
            pkt->mRuntimeId  = player->getRuntimeID();
            pkt->mtIsFromServerPlayerMovementSystem = false;
            sender->sendToServer(pkt.get());
        }
        if (mBreakToolSlot != mBreakOldSlot && mBreakOldSlot >= 0) {
            auto eq = PacketUtils::createMobEquipmentPacket(mBreakOldSlot);
            if (eq) sender->sendToServer(eq.get());
        }
    }

    straightLineTP(mBreakStandPos, mBreakPlayerPos, false);
    mIsTPing.store(false);
}

void RegionFill::tickBreakAttempt(Actor* player, uint64_t now)
{
    if (!mBreaking) return;

    if (!player || !player->getPos()) {
        mBreaking = false;
        mBreakFinished = false;
        mClearIndex++;
        mLastActionTime = now;
        return;
    }

    // Пауза после отката сервера — затем новая попытка по тому же блоку.
    if (mBreakRetryAt != 0) {
        if (now < mBreakRetryAt) return;
        mBreakRetryAt = 0;
        if (!beginBreakAttempt(mBreakPos, player)) {
            mBreaking = false;
            mBreakFinished = false;
            mClearIndex++;
            mLastActionTime = now;
        }
        return;
    }

    const bool air = isAirAt(mBreakPos);

    if (mBreakFinished) {
        if (air) {
            if (now - mBreakSawAirAt < 700) return; // окно подтверждения
            mBlocksCleared++;
            mClearIndex++;
            mLastActionTime = now;
            mBreaking = false;
            mBreakFinished = false;
            return;
        }
        // Блок вернулся после нашего Destroy — сервер откатил ломание.
        if (mBreakAttempts >= 3) {
            mClearIndex++;
            mLastActionTime = now;
            mBreaking = false;
            mBreakFinished = false;
            return;
        }
        mBreakFinished = false;
        mBreakRetryAt = now + 450;
        return;
    }

    if (air) {
        // Блок ушёл до нашего финиша (сломали извне) — стоп-инструмент-дом,
        // дальше то же окно подтверждения.
        abortBreakPackets(player);
        mBreakFinished = true;
        mBreakSawAirAt = now;
        mActionAt = now;
        return;
    }

    ++mBreakTicks;
    if (mSwing.mValue && (mBreakTicks % 4) == 0) player->swing();

    if (mBreakTicks >= mBreakRequiredTicks) {
        if (!finishBreakPackets(player)) {
            abortBreakPackets(player);
            if (mBreakAttempts >= 3) {
                mClearIndex++;
                mLastActionTime = now;
                mBreaking = false;
                return;
            }
            mBreakRetryAt = now + 450;
            return;
        }
        mBreakFinished = true;
        mBreakSawAirAt = now;
        mActionAt = now;
    }
}

// =========================================================
// PLACE BLOCK
// =========================================================

bool RegionFill::placeAnyBlockAtPos(glm::ivec3 blockPos, Actor* player)
{
    if (!player || !player->getPos()) return false;

    auto ci = ClientInstance::get();
    if (!ci) return false;
    auto sender = ci->getPacketSender();
    if (!sender) return false;

    int side = BlockUtils::getBlockPlaceFace(blockPos);
    bool airPlace = false;
    if (side == -1) {
        if (!mAirPlace.mValue) return false;
        airPlace = true;
        side = 1;
    }

    int slot = mMixedBlocks.mValue ? findMixedSlot() : findAnyPlaceableSlot();
    if (slot < 0 || slot > 35) return false;

    auto supplies  = player->getSupplies();
    auto container = supplies ? supplies->getContainer() : nullptr;
    if (!supplies || !container) return false;

    ItemStack* stack = container->getItem(slot);
    if (!stack || !stack->mItem || stack->mCount <= 0) return false;

    int       oldSlot   = supplies->mSelectedSlot;
    glm::vec3 playerPos = *player->getPos();
    glm::vec3 standPos  = glm::vec3(blockPos.x + 0.5f, blockPos.y + 2.62f, blockPos.z + 0.5f);

    mIsTPing.store(true);
    straightLineTP(playerPos, standPos, true);

    if (slot != oldSlot) {
        auto eq = PacketUtils::createMobEquipmentPacket(slot);
        if (eq) sender->sendToServer(eq.get());
    }

    if (mSwing.mValue) player->swing();

    {
        auto txn = MinecraftPackets::createPacket<InventoryTransactionPacket>();
        if (txn) {
            auto cit = std::make_unique<ItemUseInventoryTransaction>();
            cit->mActionType           = ItemUseInventoryTransaction::ActionType::Place;
            cit->mSlot                 = slot;
            cit->mItemInHand           = NetworkItemStackDescriptor(*stack);
            cit->mBlockPos             = airPlace ? blockPos : blockPos + glm::ivec3(BlockUtils::blockFaceOffsets[side]);
            cit->mFace                 = side;
            cit->mTargetBlockRuntimeId = 0;
            cit->mPlayerPos            = standPos;
            cit->mClickPos             = BlockUtils::clickPosOffsets[side];

            for (int i = 0; i < 3; i++)
                if (cit->mClickPos[i] == 0.5f)
                    cit->mClickPos[i] = MathUtils::randomFloat(-0.49f, 0.49f);

            txn->mTransaction = std::move(cit);
            sender->sendToServer(txn.get());
        }
    }

    if (slot != oldSlot) {
        auto eq = PacketUtils::createMobEquipmentPacket(oldSlot);
        if (eq) sender->sendToServer(eq.get());
    }

    straightLineTP(standPos, playerPos, false);
    mIsTPing.store(false);
    return true;
}

// =========================================================
// MAIN TICK
// Каждый выход из цикла — с проверкой границ индекса: очередь могли
// пересобрать/очистить (пауза→вкл), а индекс остался старым — это и был
// источник крашей при возобновлении.
// =========================================================

void RegionFill::onBaseTickEvent(BaseTickEvent& event)
{
    std::lock_guard<std::recursive_mutex> lk(mMutex);

    auto player = event.mActor;
    if (!player) return;
    if (mState == State::Idle) return;

    // Идёт ломание: тики честного времени и подтверждения от Delay не
    // зависят (Delay — пауза между блоками, а не внутри одного ломания).
    if (mState == State::Clearing && mBreaking) {
        tickBreakAttempt(player, NOW);
        return;
    }

    if (NOW - mLastActionTime < static_cast<uint64_t>(mDelay.mValue)) return;

    auto ci = ClientInstance::get();
    if (!ci || !ci->getBlockSource()) return;

    // ---------------- CLEARING ----------------
    if (mState == State::Clearing)
    {
        while (mClearIndex < mClearQueue.size()) {
            glm::ivec3 pos = mClearQueue[mClearIndex];

            if (isAirAt(pos)) {
                mClearIndex++; // уже чисто (в т.ч. после паузы) — не считаем сломанным
                continue;
            }

            // Старт попытки: StartDestroy уходит сейчас, финиш — после
            // честного времени в tickBreakAttempt. Индекс очереди и
            // счётчик двигаются там же, только после подтверждения.
            mBreakAttempts = 0;
            if (!beginBreakAttempt(pos, player)) {
                mClearIndex++; // нечем/нечего ломать — пропускаем блок
                mLastActionTime = NOW;
                return;
            }
            mLastActionTime = NOW;
            return;
        }

        ChatUtils::displayClientMessage("§aCleared §f{} §ablocks! Now filling...", mBlocksCleared);

        if (findAnyPlaceableSlot() == -1) {
            ChatUtils::displayClientMessage("§cNo placeable blocks in hotbar! Add blocks to continue.");
            ChatUtils::displayClientMessage("§7Tip: enable §fUse Held Slot §7or §fDebug§7.");
            mState = State::Idle;
            setEnabled(false);
            return;
        }

        mState = State::Filling;
        mFillIndex = 0;
        mFillPasses = 0;
        mLastActionTime = NOW;
        return;
    }

    // ---------------- FILLING ----------------
    if (mState == State::Filling)
    {
        if (findAnyPlaceableSlot() == -1) {
            if (NOW - mLastNoBlocksWarn > 3000) {
                mLastNoBlocksWarn = NOW;
                ChatUtils::displayClientMessage("§cNo placeable blocks in hotbar! Put blocks and wait...");
            }
            return;
        }

        while (mFillIndex < mFillQueue.size()) {
            glm::ivec3 pos = mFillQueue[mFillIndex];

            if (!isAirAt(pos)) { mFillIndex++; continue; }

            if (!mAirPlace.mValue && BlockUtils::getBlockPlaceFace(pos) == -1) { mFillIndex++; continue; }

            mActionPos = pos;
            mActionAt = NOW;
            if (placeAnyBlockAtPos(pos, player)) {
                mBlocksPlaced++;
                mFillIndex++;
                mLastActionTime = NOW;
                return;
            }
            mFillIndex++; // сервер не принял в этом проходе — добьём следующим
        }

        // Проход по очереди закончен: считаем, сколько реально осталось пустым.
        int remaining = 0;
        for (auto& pos : mFillQueue)
            if (isAirAt(pos)) remaining++;

        if (remaining == 0) {
            uint64_t elapsed = mStartTime ? (NOW - mStartTime) / 1000 : 0;
            ChatUtils::displayClientMessage(
                "§aDone! §f{} §aplaced, §f{} §acleared in §f{}s",
                mBlocksPlaced, mBlocksCleared, elapsed);
            mState = State::Idle;
            setEnabled(false);
            return;
        }

        mFillPasses++;
        if (mFillPasses >= 3) {
            uint64_t elapsed = mStartTime ? (NOW - mStartTime) / 1000 : 0;
            ChatUtils::displayClientMessage(
                "§eRegionFill stopped: §f{} §eблоков так и не встали (сервер не принимает?) за §f{}s §e— §f{} placed",
                remaining, elapsed, mBlocksPlaced);
            mState = State::Idle;
            setEnabled(false);
            return;
        }

        mFillIndex = 0;
        mLastActionTime = NOW;
    }
}

// =========================================================
// PACKETS
// =========================================================

void RegionFill::onPacketOutEvent(PacketOutEvent& event)
{
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    if (event.mPacket && event.mPacket->getId() == PacketID::MovePlayer) {
        auto pkt = event.getPacket<MovePlayerPacket>();
        if (pkt) mRots = {pkt->mRot.x, pkt->mRot.y, pkt->mYHeadRot};
    }
}

void RegionFill::onPacketInEvent(PacketInEvent& event)
{
    if (!mSilentAccept.mValue) return;
    if (!mIsTPing.load()) return;

    std::lock_guard<std::recursive_mutex> lk(mMutex);
    if (!event.mPacket || event.mPacket->getId() != PacketID::MovePlayer) return;

    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return;
    auto pkt = event.getPacket<MovePlayerPacket>();
    if (!pkt) return;
    if (pkt->mPlayerID == player->getRuntimeID()) {
        event.cancel();
        auto sender = ClientInstance::get()->getPacketSender();
        if (sender) sender->sendToServer(pkt.get());
    }
}

// =========================================================
// RENDER
// =========================================================

void RegionFill::onRenderEvent(RenderEvent& event)
{
    std::lock_guard<std::recursive_mutex> lk(mMutex);

    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return;

    if (mShowSelection.mValue && hasValidSelection()) renderSelection();
    if (mShowCurrent.mValue && mState != State::Idle)   renderCurrentBlock();
    if (mShowProgress.mValue && mState != State::Idle)  renderProgress();

    {
        uint64_t now = NOW;
        if (mLastPathTime + 500 < now) { mPacketPositions.clear(); return; }
        if (mPacketPositions.empty()) return;

        float alpha = std::clamp(1.f - float(now - mLastPathTime) / 500.f, 0.f, 1.f);

        auto                drawList = ImGui::GetBackgroundDrawList();
        std::vector<ImVec2> pts;
        for (auto& pos : mPacketPositions) {
            ImVec2 sp;
            if (RenderUtils::worldToScreen(pos, sp)) pts.push_back(sp);
        }
        for (size_t i = 0; i + 1 < pts.size(); i++) {
            ImColor c = ColorUtils::getThemedColor(static_cast<float>(i) * 0.05f);
            c.Value.w *= alpha;
            drawList->AddLine(pts[i], pts[i + 1], c, 2.f);
        }
    }
}

void RegionFill::renderSelection()
{
    glm::vec3 mn = glm::vec3(getSelectionMin());
    glm::vec3 mx = glm::vec3(getSelectionMax()) + glm::vec3(1.0f);
    AABB box(mn, mx, true);
    RenderUtils::drawOutlinedAABB(box, true, ImColor(0.0f, 0.7f, 1.0f, 0.8f));
}

// Бокс ровно на блоке, который ломается (Clearing) или ставится (Filling)
// прямо сейчас. Позиция берётся из того же места, что и действие в тике
// (mActionPos), поэтому бокс и реальный блок совпадают по построению.
// При ломании блок локально чистится сразу (предсказание в finishBreakPackets),
// поэтому бокс держим ещё полсекунды после действия — иначе он мигал бы
// ровно в момент реальной поломки и был невидим. При установке бокс живёт,
// пока клетка пустая (блок встал — гаснет сам).
void RegionFill::renderCurrentBlock()
{
    if (mActionPos.x == INT_MAX) return;

    const bool air = isAirAt(mActionPos);
    if (mState == State::Clearing && air && NOW - mActionAt >= 500) return;
    if (mState == State::Filling && !air) return;

    glm::vec3 mn = glm::vec3(mActionPos);
    glm::vec3 mx = mn + glm::vec3(1.0f);
    AABB box(mn, mx, true);
    ImColor col = (mState == State::Clearing)
        ? ImColor(1.0f, 0.45f, 0.15f, 0.95f)   // ломаем — тёплый оранжевый
        : ImColor(0.2f, 0.9f, 1.0f, 0.95f);    // ставим — циан
    RenderUtils::drawOutlinedAABB(box, true, col);
}

void RegionFill::renderProgress()
{
    auto   drawList = ImGui::GetBackgroundDrawList();
    ImVec2 ss       = ImGui::GetIO().DisplaySize;

    float barW = 300.f, barH = 22.f;
    float barX = (ss.x - barW) / 2.f;
    float barY = ss.y - 100.f;

    drawList->AddRectFilled(
        {barX - 2, barY - 2}, {barX + barW + 2, barY + barH + 2},
        ImColor(0.f, 0.f, 0.f, 0.8f), 6.f);

    float       progress = 0.f;
    std::string text;
    ImColor     color;

    if (mState == State::Clearing) {
        progress = mTotalToClear > 0 ? float(mClearIndex) / float(mTotalToClear) : 1.f;
        text  = fmt::format("Clearing: {}/{}", mClearIndex, mTotalToClear);
        color = ImColor(1.f, 0.3f, 0.3f, 0.9f);
    } else {
        progress = mTotalToFill > 0 ? float(mFillIndex) / float(mTotalToFill) : 1.f;
        text  = fmt::format("Filling: {}/{} (placed {})", mFillIndex, mTotalToFill, mBlocksPlaced);
        color = ImColor(0.2f, 0.8f, 0.2f, 0.9f);
    }

    drawList->AddRectFilled({barX, barY}, {barX + barW * progress, barY + barH}, color, 4.f);
    drawList->AddRect({barX, barY}, {barX + barW, barY + barH}, ImColor(1.f, 1.f, 1.f, 0.5f), 4.f);

    ImVec2 ts = ImGui::CalcTextSize(text.c_str());
    drawList->AddText({barX + (barW - ts.x) / 2.f, barY + (barH - ts.y) / 2.f},
        ImColor(1.f, 1.f, 1.f, 1.f), text.c_str());

    if (mStartTime > 0) {
        uint64_t    elapsed = (NOW - mStartTime) / 1000;
        std::string t       = fmt::format("{}s", elapsed);
        ImVec2      tts     = ImGui::CalcTextSize(t.c_str());
        drawList->AddText({barX + barW - tts.x, barY - tts.y - 4},
            ImColor(0.7f, 0.7f, 0.7f, 0.8f), t.c_str());
    }
}
