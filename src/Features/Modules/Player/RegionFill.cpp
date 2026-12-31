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
#include <limits>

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

    // Валяться в воздухе не должно: NaN/бесконечность в позиции — это либо
    // кривой пакет, либо уже сломанный мир. Такую телепорт-цепочку не строим
    // вообще (иначе цикл по расстоянию уходит в бесконечность).
    bool finiteVec(const glm::vec3& v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    bool isAirBlock(BlockSource* source, const glm::ivec3& pos)
    {
        if (!source) return true;
        Block* block = source->getBlock(pos);
        if (!block || !block->mLegacy) return true;
        return block->mLegacy->isAir();
    }

    // Пока объект жив — mIsTPing поднят. Любой ранний return из функции
    // (а их теперь много: проверки на nullptr) сам сбрасывает флаг, и Silent
    // Accept не остаётся «залипшим» на следующую сессию.
    struct TpFlagGuard
    {
        bool& flag;
        explicit TpFlagGuard(bool& f) : flag(f) { flag = true; }
        ~TpFlagGuard() { flag = false; }
    };
}

// =========================================================
// СБРОС СОСТОЯНИЯ
// =========================================================

void RegionFill::resetState(bool clearQueues)
{
    mState          = State::Idle;
    mIsTPing        = false;
    mClearIndex     = 0;
    mFillIndex      = 0;
    mBlocksCleared  = 0;
    mBlocksPlaced   = 0;
    mPassPlaced     = 0;
    mTotalToClear   = 0;
    mTotalToFill    = 0;
    mLastActionTime = 0;
    mStartTime      = 0;
    mLastNoBlocksWarn = 0;
    mAbortPending   = false;
    mAbortReason.clear();

    if (clearQueues)
    {
        mClearQueue.clear();
        mFillQueue.clear();
        mClearQueue.shrink_to_fit();
        mFillQueue.shrink_to_fit();
    }

    std::lock_guard<std::mutex> lk(mMutex);
    mPacketPositions.clear();
    mLastPathTime = 0;
}

void RegionFill::requestAbort(const std::string& reason)
{
    mAbortPending = true;
    mAbortReason  = reason;
}

// =========================================================
// ENABLE / DISABLE
// =========================================================
//
// Порядок важен: сначала всё проверяем и только потом вешаем слушатели.
// Если проверка не прошла — модуль выключается «как есть», без слушателей,
// которые потом дёргались бы на уже освобождённом состоянии (прошлая версия
// именно так и падала при выключении-включении).

void RegionFill::onEnable()
{
    resetState(true);

    auto ci = ClientInstance::get();
    if (!ci)
    {
        setEnabled(false);
        return;
    }

    auto player = ci->getLocalPlayer();
    if (!player)
    {
        ChatUtils::displayClientMessage("§cYou must be in a world!");
        setEnabled(false);
        return;
    }

    auto source = ci->getBlockSource();
    if (!source)
    {
        ChatUtils::displayClientMessage("§cWorld is not loaded yet — try again in a second.");
        setEnabled(false);
        return;
    }

    auto supplies = player->getSupplies();
    if (!supplies)
    {
        ChatUtils::displayClientMessage("§cInventory is not ready — try again in a second.");
        setEnabled(false);
        return;
    }

    mHeldSlot    = supplies->mSelectedSlot;
    if (mHeldSlot < 0 || mHeldSlot > 8) mHeldSlot = -1;
    mWorldSource = source;

    if (mDebug.mValue) dumpHotbar();

    if (!hasValidSelection())
    {
        ChatUtils::displayClientMessage("§cSet pos1 and pos2 first! (.spos1 / .spos2)");
        setEnabled(false);
        return;
    }

    if (auto rot = player->getActorRotationComponent())
        mRots = { rot->mPitch, rot->mYaw, rot->mYaw };

    glm::ivec3 sz = getSelectionMax() - getSelectionMin() + glm::ivec3(1);
    const long long volume = static_cast<long long>(sz.x) * sz.y * sz.z;
    if (volume <= 0)
    {
        ChatUtils::displayClientMessage("§cSelection is empty (pos1 == pos2?).");
        setEnabled(false);
        return;
    }
    if (volume > kMaxVolume)
    {
        ChatUtils::displayClientMessage(
            "§cRegion too big: §f{}§c blocks (max §f{}§c).",
            volume, kMaxVolume);
        setEnabled(false);
        return;
    }

    if (!buildQueues())
    {
        ChatUtils::displayClientMessage("§cCould not read the region — world not ready?");
        setEnabled(false);
        return;
    }

    if (mClearFirst.mValue && !mClearQueue.empty())
    {
        ChatUtils::displayClientMessage(
            "§eRegionFill: §f{}x{}x{} §e(§f{} §evolume)", sz.x, sz.y, sz.z, volume);
        ChatUtils::displayClientMessage(
            "§eClearing §f{} §eblocks, then filling §f{}", mTotalToClear, mTotalToFill);
        if (findAnyPlaceableSlot() == -1)
            ChatUtils::displayClientMessage(
                "§7(no placeable blocks in hotbar yet — add some before clearing finishes)");
        mState = State::Clearing;
    }
    else
    {
        if (findAnyPlaceableSlot() == -1)
        {
            ChatUtils::displayClientMessage("§cNo placeable blocks in hotbar!");
            ChatUtils::displayClientMessage(
                "§7Tip: enable §fUse Held Slot §7or §fDebug §7to see what the module detects.");
            setEnabled(false);
            return;
        }
        ChatUtils::displayClientMessage(
            "§aRegionFill: §f{}x{}x{} §a— filling §f{} §ablocks{}",
            sz.x, sz.y, sz.z, mTotalToFill,
            mNearestFirst.mValue ? "§7 (from the nearest block)" : "");
        mState = State::Filling;
    }

    mStartTime      = NOW;
    mLastActionTime = 0;

    gFeatureManager->mDispatcher->listen<BaseTickEvent,  &RegionFill::onBaseTickEvent>(this);
    gFeatureManager->mDispatcher->listen<PacketOutEvent, &RegionFill::onPacketOutEvent,
        nes::event_priority::ABSOLUTE_LAST>(this);
    gFeatureManager->mDispatcher->listen<PacketInEvent,  &RegionFill::onPacketInEvent>(this);
    gFeatureManager->mDispatcher->listen<RenderEvent,    &RegionFill::onRenderEvent>(this);
}

void RegionFill::onDisable()
{
    gFeatureManager->mDispatcher->deafen<BaseTickEvent,  &RegionFill::onBaseTickEvent>(this);
    gFeatureManager->mDispatcher->deafen<PacketOutEvent, &RegionFill::onPacketOutEvent>(this);
    gFeatureManager->mDispatcher->deafen<PacketInEvent,  &RegionFill::onPacketInEvent>(this);
    gFeatureManager->mDispatcher->deafen<RenderEvent,    &RegionFill::onRenderEvent>(this);

    if (mState != State::Idle && mStartTime != 0)
    {
        const uint64_t elapsed = (NOW - mStartTime) / 1000;
        ChatUtils::displayClientMessage(
            "§eStopped: §f{} §eplaced, §f{} §ecleared in §f{}s",
            mBlocksPlaced, mBlocksCleared, elapsed);
    }

    resetState(true);
    mWorldSource = nullptr;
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
// BUILD QUEUES
// =========================================================

bool RegionFill::buildQueues()
{
    mClearQueue.clear();
    mFillQueue.clear();
    mClearIndex = mFillIndex = 0;
    mTotalToClear = mTotalToFill = 0;

    auto source = ClientInstance::get() ? ClientInstance::get()->getBlockSource() : nullptr;
    if (!source) return false;

    const glm::ivec3 mn = getSelectionMin();
    const glm::ivec3 mx = getSelectionMax();

    const long long volume = static_cast<long long>(mx.x - mn.x + 1) *
                             (mx.y - mn.y + 1) * (mx.z - mn.z + 1);
    if (volume <= 0 || volume > kMaxVolume) return false;

    mClearQueue.reserve(static_cast<size_t>(volume));
    mFillQueue.reserve(static_cast<size_t>(volume));

    for (int y = mx.y; y >= mn.y; y--)
    for (int x = mn.x; x <= mx.x; x++)
    for (int z = mn.z; z <= mx.z; z++)
    {
        const glm::ivec3 pos(x, y, z);

        if (!isAirBlock(source, pos) && mClearFirst.mValue)
            mClearQueue.push_back(pos);
        mFillQueue.push_back(pos);
    }

    mTotalToClear = static_cast<int>(mClearQueue.size());
    mTotalToFill  = static_cast<int>(mFillQueue.size());
    mClearIndex   = 0;
    mFillIndex    = 0;
    return true;
}

// Кладёт самый близкий к игроку блок из очереди на позицию `from`, чтобы его
// обработать следующим. Смотрим не всю очередь, а первые kNearestScan
// оставшихся — этого достаточно, чтобы идти «от себя наружу», и не тратить
// кадр на обход сотен тысяч записей.
void RegionFill::takeNearest(std::vector<glm::ivec3>& queue, size_t from, const glm::vec3& pos)
{
    if (from + 1 >= queue.size()) return;

    const size_t last = std::min(queue.size(), from + kNearestScan);
    size_t best = from;
    float  bestDist = std::numeric_limits<float>::max();

    for (size_t i = from; i < last; i++)
    {
        const glm::vec3 d = glm::vec3(queue[i]) + glm::vec3(0.5f) - pos;
        const float dist  = glm::dot(d, d);
        if (dist < bestDist)
        {
            bestDist = dist;
            best     = i;
        }
    }
    if (best != from) std::swap(queue[from], queue[best]);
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
    auto player = ClientInstance::get() ? ClientInstance::get()->getLocalPlayer() : nullptr;
    if (!player) return;
    auto supplies = player->getSupplies();
    if (!supplies) return;
    auto container = supplies->getContainer();
    if (!container) return;

    ChatUtils::displayClientMessage("§e--- RegionFill hotbar dump (selected = {}) ---", supplies->mSelectedSlot);
    for (int i = 0; i < 9; i++)
    {
        ItemStack* s = container->getItem(i);
        if (!s || !s->mItem || !s->getItem())
        {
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
    auto player = ClientInstance::get() ? ClientInstance::get()->getLocalPlayer() : nullptr;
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

    auto player = ClientInstance::get() ? ClientInstance::get()->getLocalPlayer() : nullptr;
    if (!player) return findAnyPlaceableSlot();
    auto supplies = player->getSupplies();
    if (!supplies) return findAnyPlaceableSlot();
    auto container = supplies->getContainer();
    if (!container) return findAnyPlaceableSlot();

    std::vector<int> slots;
    std::vector<std::string> seenNames;

    for (int i = 0; i < 9; i++)
    {
        ItemStack* stack = container->getItem(i);
        if (!isPlaceableBlock(stack)) continue;

        if (mDiverseOnly.mValue)
        {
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

std::shared_ptr<MovePlayerPacket> RegionFill::createPacketForPos(glm::vec3 pos, bool onGround)
{
    auto pkt = MinecraftPackets::createPacket<MovePlayerPacket>();
    if (!pkt) return nullptr;

    auto player = ClientInstance::get() ? ClientInstance::get()->getLocalPlayer() : nullptr;
    if (!player) return nullptr;

    pkt->mPos              = pos;
    pkt->mPlayerID         = player->getRuntimeID();
    pkt->mRot              = { mRots.x, mRots.y };
    pkt->mYHeadRot         = mRots.z;
    pkt->mResetPosition    = PositionMode::Teleport;
    pkt->mOnGround         = onGround;
    pkt->mRidingID         = -1;
    pkt->mCause            = TeleportationCause::Unknown;
    pkt->mSourceEntityType = ActorType::Player;
    pkt->mTick             = 0;
    return pkt;
}

// Цепочка телепорт-пакетов, как у .tp. Длина цепочки ограничена
// kMaxTPPackets: на большом расстоянии шаг сам становится больше. Раньше
// перелёт «игрок -> регион» на 30000 блоков превращался в 3750 пакетов за
// один тик (а потом ещё столько же обратно) — игра просто умирала.
void RegionFill::straightLineTP(glm::vec3 from, glm::vec3 to, bool saveForRender)
{
    auto ci = ClientInstance::get();
    if (!ci) return;
    auto sender = ci->getPacketSender();
    if (!sender) return;
    if (!finiteVec(from) || !finiteVec(to)) return;

    float dist = glm::length(to - from);
    if (dist < 0.01f)
    {
        auto pkt = createPacketForPos(to);
        if (pkt) sender->sendToServer(pkt.get());
        return;
    }

    float step = std::max(mStepDistance.mValue, 0.5f);
    // Укрупняем шаг, чтобы уложиться в лимит пакетов.
    step = std::max(step, dist / static_cast<float>(kMaxTPPackets));

    const glm::vec3 dir = (to - from) / dist;
    glm::vec3 cur = from;

    std::vector<glm::vec3> positions;
    positions.reserve(static_cast<size_t>(std::min<int>(kMaxTPPackets + 1,
        static_cast<int>(dist / step) + 1)));

    int guard = 0;
    while (glm::distance(cur, to) > step && guard++ < kMaxTPPackets)
    {
        cur += dir * step;
        positions.push_back(cur);
        if (auto pkt = createPacketForPos(cur)) sender->sendToServer(pkt.get());
    }
    positions.push_back(to);
    if (auto pkt = createPacketForPos(to)) sender->sendToServer(pkt.get());

    if (saveForRender)
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mPacketPositions = std::move(positions);
        mLastPathTime    = NOW;
    }
}

// =========================================================
// BREAK BLOCK
// =========================================================

void RegionFill::breakBlockAtPos(glm::ivec3 pos, Actor* player, BlockSource* source)
{
    if (!player || !source) return;

    auto ci = ClientInstance::get();
    if (!ci) return;
    auto sender = ci->getPacketSender();
    if (!sender) return;

    Block* block = source->getBlock(pos);
    if (!block || !block->mLegacy || block->mLegacy->isAir()) return;

    auto supplies = player->getSupplies();
    if (!supplies) return;
    auto container = supplies->getContainer();
    if (!container) return;

    int face = BlockUtils::getExposedFace(pos);
    if (face < 0 || face > 5) face = 1;

    const int oldSlot = supplies->mSelectedSlot;
    int bestTool = ItemUtils::getBestBreakingTool(block, false);
    if (bestTool < 0 || bestTool > 35) bestTool = oldSlot;

    // Без предмета в руке дескриптор делать не из чего — ломаем тем, что есть,
    // но пакет не собираем из nullptr (раньше это и было падение).
    ItemStack* toolStack = container->getItem(bestTool);
    if (!toolStack)
    {
        bestTool  = oldSlot;
        toolStack = container->getItem(bestTool);
    }
    if (!toolStack) return;

    const glm::vec3 playerPos = *player->getPos();
    const glm::vec3 standPos  = glm::vec3(pos.x + 0.5f, pos.y + 2.62f, pos.z + 0.5f);

    TpFlagGuard tp(mIsTPing);
    straightLineTP(playerPos, standPos, true);

    if (bestTool != oldSlot)
        if (auto eq = PacketUtils::createMobEquipmentPacket(bestTool))
            sender->sendToServer(eq.get());

    if (mSwing.mValue) player->swing();

    if (auto pkt = MinecraftPackets::createPacket<PlayerActionPacket>())
    {
        pkt->mPos        = pos;
        pkt->mResultPos  = pos;
        pkt->mFace       = face;
        pkt->mAction     = PlayerActionType::StartDestroyBlock;
        pkt->mRuntimeId  = player->getRuntimeID();
        pkt->mtIsFromServerPlayerMovementSystem = false;
        sender->sendToServer(pkt.get());
    }
    if (auto pkt = MinecraftPackets::createPacket<PlayerActionPacket>())
    {
        pkt->mPos        = pos;
        pkt->mResultPos  = pos;
        pkt->mFace       = face;
        pkt->mAction     = PlayerActionType::StopDestroyBlock;
        pkt->mRuntimeId  = player->getRuntimeID();
        pkt->mtIsFromServerPlayerMovementSystem = false;
        sender->sendToServer(pkt.get());
    }
    if (auto txn = MinecraftPackets::createPacket<InventoryTransactionPacket>())
    {
        auto cit = std::make_unique<ItemUseInventoryTransaction>();
        cit->mActionType           = ItemUseInventoryTransaction::ActionType::Destroy;
        cit->mSlot                 = bestTool;
        cit->mItemInHand           = NetworkItemStackDescriptor(*toolStack);
        cit->mBlockPos             = pos;
        cit->mFace                 = face;
        cit->mTargetBlockRuntimeId = 0;
        cit->mPlayerPos            = standPos;
        cit->mClickPos             = { 0.5f, 1.0f, 0.5f };
        txn->mTransaction          = std::move(cit);
        sender->sendToServer(txn.get());
    }

    if (bestTool != oldSlot)
        if (auto eq = PacketUtils::createMobEquipmentPacket(oldSlot))
            sender->sendToServer(eq.get());

    TRY_CALL([&]() { BlockUtils::clearBlock(pos); });

    straightLineTP(standPos, playerPos, false);
}

// =========================================================
// PLACE BLOCK
// =========================================================

bool RegionFill::placeAnyBlockAtPos(glm::ivec3 blockPos, Actor* player, BlockSource* source)
{
    if (!player || !source) return false;

    auto ci = ClientInstance::get();
    if (!ci) return false;
    auto sender = ci->getPacketSender();
    if (!sender) return false;

    int side = BlockUtils::getBlockPlaceFace(blockPos);
    bool airPlace = false;
    if (side < 0 || side > 5)
    {
        if (!mAirPlace.mValue) return false;
        airPlace = true;
        side = 1;
    }

    const int slot = mMixedBlocks.mValue ? findMixedSlot() : findAnyPlaceableSlot();
    if (slot < 0 || slot > 8) return false;

    auto supplies = player->getSupplies();
    if (!supplies) return false;
    auto container = supplies->getContainer();
    if (!container) return false;

    ItemStack* placeStack = container->getItem(slot);
    if (!placeStack || !placeStack->mItem) return false;

    const int       oldSlot   = supplies->mSelectedSlot;
    const glm::vec3 playerPos = *player->getPos();
    const glm::vec3 standPos  = glm::vec3(blockPos.x + 0.5f, blockPos.y + 2.62f, blockPos.z + 0.5f);

    TpFlagGuard tp(mIsTPing);
    straightLineTP(playerPos, standPos, true);

    if (slot != oldSlot)
        if (auto eq = PacketUtils::createMobEquipmentPacket(slot))
            sender->sendToServer(eq.get());

    if (mSwing.mValue) player->swing();

    {
        auto txn = MinecraftPackets::createPacket<InventoryTransactionPacket>();
        if (!txn) return false;

        auto cit = std::make_unique<ItemUseInventoryTransaction>();
        cit->mActionType           = ItemUseInventoryTransaction::ActionType::Place;
        cit->mSlot                 = slot;
        cit->mItemInHand           = NetworkItemStackDescriptor(*placeStack);
        cit->mBlockPos             = airPlace ? blockPos : blockPos + glm::ivec3(BlockUtils::blockFaceOffsets[side]);
        cit->mFace                 = side;
        cit->mTargetBlockRuntimeId = 0;
        cit->mPlayerPos            = standPos;

        auto it = BlockUtils::clickPosOffsets.find(side);
        cit->mClickPos = (it != BlockUtils::clickPosOffsets.end()) ? it->second : glm::vec3(0.5f);

        for (int i = 0; i < 3; i++)
            if (cit->mClickPos[i] == 0.5f)
                cit->mClickPos[i] = MathUtils::randomFloat(-0.49f, 0.49f);

        txn->mTransaction = std::move(cit);
        sender->sendToServer(txn.get());
    }

    if (slot != oldSlot)
        if (auto eq = PacketUtils::createMobEquipmentPacket(oldSlot))
            sender->sendToServer(eq.get());

    straightLineTP(standPos, playerPos, false);
    return true;
}

// =========================================================
// MAIN TICK
// =========================================================

void RegionFill::onBaseTickEvent(BaseTickEvent& event)
{
    auto player = event.mActor;
    if (!player) return;

    if (mAbortPending)
    {
        const std::string why = mAbortReason.empty() ? std::string("aborted") : mAbortReason;
        mAbortPending = false;
        ChatUtils::displayClientMessage("§cRegionFill stopped: §f{}", why);
        setEnabled(false);
        return;
    }

    if (mState == State::Idle) return;

    auto ci = ClientInstance::get();
    if (!ci) { requestAbort("client lost"); return; }

    auto source = ci->getBlockSource();
    if (!source) { requestAbort("world unloaded"); return; }

    if (mWorldSource && source != mWorldSource)
    {
        requestAbort("world/dimension changed");
        return;
    }

    if (!ci->getLevelRenderer()) { requestAbort("level not loaded"); return; }

    if (NOW - mLastActionTime < static_cast<uint64_t>(std::max(0.f, mDelay.mValue))) return;

    // ---------------- CLEARING ----------------
    if (mState == State::Clearing)
    {
        const glm::vec3 playerPos = *player->getPos();

        while (mClearIndex < mClearQueue.size())
        {
            if (mNearestFirst.mValue)
                takeNearest(mClearQueue, mClearIndex, playerPos);

            const glm::ivec3 pos = mClearQueue[mClearIndex];

            if (isAirBlock(source, pos))
            {
                mClearIndex++;
                mBlocksCleared++;
                continue;
            }

            breakBlockAtPos(pos, player, source);
            mBlocksCleared++;
            mClearIndex++;
            mLastActionTime = NOW;
            return;
        }

        ChatUtils::displayClientMessage("§aCleared §f{} §ablocks! Now filling...", mBlocksCleared);

        if (findAnyPlaceableSlot() == -1)
        {
            ChatUtils::displayClientMessage("§cNo placeable blocks in hotbar! Add blocks to continue.");
            ChatUtils::displayClientMessage("§7Tip: enable §fUse Held Slot §7or §fDebug§7.");
            setEnabled(false);
            return;
        }

        mState      = State::Filling;
        mFillIndex  = 0;
        mPassPlaced = 0;
        return;
    }

    // ---------------- FILLING ----------------
    if (mState == State::Filling)
    {
        if (findAnyPlaceableSlot() == -1)
        {
            if (NOW - mLastNoBlocksWarn > 3000)
            {
                mLastNoBlocksWarn = NOW;
                ChatUtils::displayClientMessage("§cNo placeable blocks in hotbar! Put blocks and wait...");
            }
            return;
        }

        const glm::vec3 playerPos = *player->getPos();

        while (mFillIndex < mFillQueue.size())
        {
            if (mNearestFirst.mValue)
                takeNearest(mFillQueue, mFillIndex, playerPos);

            const glm::ivec3 pos = mFillQueue[mFillIndex];

            if (!isAirBlock(source, pos))
            {
                mFillIndex++;
                continue;
            }

            if (!mAirPlace.mValue && BlockUtils::getBlockPlaceFace(pos) < 0)
            {
                mFillIndex++;
                continue;
            }

            if (placeAnyBlockAtPos(pos, player, source))
            {
                mBlocksPlaced++;
                mPassPlaced++;
                mFillIndex++;
                mLastActionTime = NOW;
                return;
            }
            mFillIndex++;
        }

        // Проход закончился. Если за этот проход ни один блок не встал —
        // дальше пробовать нечего (кончились блоки / регион не тот), иначе
        // модуль вечно крутил бы один и тот же список.
        bool allFilled = true;
        for (const auto& pos : mFillQueue)
        {
            if (isAirBlock(source, pos)) { allFilled = false; break; }
        }

        if (allFilled)
        {
            const uint64_t elapsed = mStartTime ? (NOW - mStartTime) / 1000 : 0;
            ChatUtils::displayClientMessage(
                "§aDone! §f{} §aplaced, §f{} §acleared in §f{}s",
                mBlocksPlaced, mBlocksCleared, elapsed);
            mState = State::Idle;
            setEnabled(false);
            return;
        }

        if (mPassPlaced == 0)
        {
            ChatUtils::displayClientMessage(
                "§cRegionFill: no block could be placed (§f{}§c left) — stopped",
                mTotalToFill - mBlocksPlaced);
            mState = State::Idle;
            setEnabled(false);
            return;
        }

        mFillIndex  = 0;
        mPassPlaced = 0;
    }
}

// =========================================================
// PACKETS
// =========================================================

void RegionFill::onPacketOutEvent(PacketOutEvent& event)
{
    if (!event.mPacket) return;
    if (event.mPacket->getId() != PacketID::MovePlayer) return;

    auto pkt = event.getPacket<MovePlayerPacket>();
    if (!pkt) return;

    mRots = { pkt->mRot.x, pkt->mRot.y, pkt->mYHeadRot };
}

void RegionFill::onPacketInEvent(PacketInEvent& event)
{
    if (!mSilentAccept.mValue) return;
    if (!mIsTPing) return;
    if (!event.mPacket) return;
    if (event.mPacket->getId() != PacketID::MovePlayer) return;

    auto ci = ClientInstance::get();
    if (!ci) return;
    auto player = ci->getLocalPlayer();
    if (!player) return;
    auto sender = ci->getPacketSender();
    if (!sender) return;

    auto pkt = event.getPacket<MovePlayerPacket>();
    if (!pkt) return;
    if (pkt->mPlayerID != player->getRuntimeID()) return;

    event.cancel();
    sender->sendToServer(pkt);
}

// =========================================================
// RENDER
// =========================================================

void RegionFill::onRenderEvent(RenderEvent& event)
{
    auto player = ClientInstance::get() ? ClientInstance::get()->getLocalPlayer() : nullptr;
    if (!player) return;

    if (mShowSelection.mValue && hasValidSelection()) renderSelection();
    if (mShowProgress.mValue && mState != State::Idle)  renderProgress();

    // Следующий блок в работе — отдельная рамка: сразу видно, откуда модуль
    // начинает и куда двигается (жёлтая — ломает, зелёная — ставит).
    if (mShowSelection.mValue)
    {
        const std::vector<glm::ivec3>* queue = nullptr;
        size_t                        index = 0;
        ImColor                       color(1.f, 0.85f, 0.2f, 0.9f);

        if (mState == State::Clearing && mClearIndex < mClearQueue.size())
        {
            queue = &mClearQueue;
            index = mClearIndex;
        }
        else if (mState == State::Filling && mFillIndex < mFillQueue.size())
        {
            queue = &mFillQueue;
            index = mFillIndex;
            color = ImColor(0.3f, 1.f, 0.4f, 0.9f);
        }

        if (queue)
        {
            const glm::vec3 pos = glm::vec3((*queue)[index]);
            AABB box(pos, pos + glm::vec3(1.f), true);
            // Ровно тот блок, который модуль трогает следующим: настоящая
            // коробка по 12 рёбрам, а не ломаная «по hull».
            RenderUtils::drawBox3D(box, color, true, 1.8f);
        }
    }

    {
        std::lock_guard<std::mutex> lk(mMutex);
        const uint64_t now = NOW;
        if (mLastPathTime + 500 < now) { mPacketPositions.clear(); return; }
        if (mPacketPositions.empty()) return;

        const float alpha = std::clamp(1.f - float(now - mLastPathTime) / 500.f, 0.f, 1.f);

        auto                drawList = ImGui::GetBackgroundDrawList();
        std::vector<ImVec2> pts;
        for (auto& pos : mPacketPositions)
        {
            ImVec2 sp;
            if (RenderUtils::worldToScreen(pos, sp)) pts.push_back(sp);
        }
        for (size_t i = 0; i + 1 < pts.size(); i++)
        {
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
    RenderUtils::drawBox3D(box, ImColor(0.0f, 0.7f, 1.0f, 0.8f), false, 1.4f);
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

    if (mState == State::Clearing)
    {
        progress = mTotalToClear > 0 ? float(mClearIndex) / float(mTotalToClear) : 1.f;
        text  = fmt::format("Clearing: {}/{}", mClearIndex, mTotalToClear);
        color = ImColor(1.f, 0.3f, 0.3f, 0.9f);
    }
    else
    {
        progress = mTotalToFill > 0 ? float(mBlocksPlaced) / float(mTotalToFill) : 1.f;
        text  = fmt::format("Filling: {}/{}", mBlocksPlaced, mTotalToFill);
        color = ImColor(0.2f, 0.8f, 0.2f, 0.9f);
    }

    progress = std::clamp(progress, 0.f, 1.f);

    drawList->AddRectFilled({barX, barY}, {barX + barW * progress, barY + barH}, color, 4.f);
    drawList->AddRect({barX, barY}, {barX + barW, barY + barH}, ImColor(1.f, 1.f, 1.f, 0.5f), 4.f);

    ImVec2 ts = ImGui::CalcTextSize(text.c_str());
    drawList->AddText({barX + (barW - ts.x) / 2.f, barY + (barH - ts.y) / 2.f},
        ImColor(1.f, 1.f, 1.f, 1.f), text.c_str());

    if (mStartTime > 0)
    {
        uint64_t    elapsed = (NOW - mStartTime) / 1000;
        std::string t       = fmt::format("{}s", elapsed);
        ImVec2      tts     = ImGui::CalcTextSize(t.c_str());
        drawList->AddText({barX + barW - tts.x, barY - tts.y - 4},
            ImColor(0.7f, 0.7f, 0.7f, 0.8f), t.c_str());
    }
}
