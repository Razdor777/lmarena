//
// Created by vastrakai on 7/7/2024.
//

#include "BlockUtils.hpp"

#include <Features/Events/BlockChangedEvent.hpp>
#include <Features/FeatureManager.hpp>
#include <SDK/Minecraft/ClientInstance.hpp>
#include <SDK/Minecraft/Actor/Actor.hpp>
#include <SDK/Minecraft/Actor/GameMode.hpp>
#include <SDK/Minecraft/Actor/SyncedPlayerMovementSettings.hpp>
#include <SDK/Minecraft/Inventory/PlayerInventory.hpp>
#include <SDK/Minecraft/Network/LoopbackPacketSender.hpp>
#include <SDK/Minecraft/Network/MinecraftPackets.hpp>
#include <SDK/Minecraft/World/BlockSource.hpp>
#include <SDK/Minecraft/World/BlockLegacy.hpp>
#include <SDK/Minecraft/World/HitResult.hpp>
#include <SDK/Minecraft/World/Level.hpp>
#include <SDK/Minecraft/Network/Packets/PlayerActionPacket.hpp>
#include <SDK/Minecraft/Network/Packets/InventoryTransactionPacket.hpp>
#include <SDK/Minecraft/Network/Packets/UpdateBlockPacket.hpp>
#include <SDK/Minecraft/World/Chunk/LevelChunk.hpp>
#include <SDK/Minecraft/World/Chunk/SubChunkBlockStorage.hpp>
#include <Utils/GameUtils/PacketUtils.hpp>


bool BlockUtils::isGoodBlock(glm::ivec3 blockPos)
{
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return false;
    Block* block = ClientInstance::get()->getBlockSource()->getBlock(blockPos);
    if (!block) return false;
    BlockLegacy* legacy = block->toLegacy();
    if (!legacy) return false;

    // Use isAir() which correctly handles modern blocks (campfire etc.)
    if (legacy->isAir()) return false;

    int blockId = legacy->getBlockId();
    bool isLiquid = (8 <= blockId && blockId <= 11);
    if (isLiquid) return false;

    // Must block motion to be considered a "good" (solid) block
    if (!legacy->mMaterial || !legacy->mMaterial->mIsBlockingMotion) return false;
    return true;
}


std::vector<BlockInfo> BlockUtils::getBlockList(const glm::ivec3& position, float r)
{
    std::vector<BlockInfo> blocks = {};

    const auto blockSource = ClientInstance::get()->getBlockSource();

    auto newBlocks = std::vector<BlockInfo>();


    const int radius = static_cast<int>(r);
    newBlocks.reserve(radius * radius * radius);

    for (int x = position.x - radius; x < position.x + radius; x++)
        for (int y = position.y - radius; y < position.y + radius; y++)
            for (int z = position.z - radius; z < position.z + radius; z++)
                if (const auto block = blockSource->getBlock({ x, y, z }))
                    newBlocks.push_back({ block, { x, y, z } });


    return newBlocks;
}

bool BlockUtils::isOverVoid(glm::vec3 vec)
{
    vec = glm::floor(vec);
    std::vector<Block*> blocksUntilZero;

    auto player = ClientInstance::get()->getLocalPlayer();
    for (int i = vec.y; i >= 0; i--)
    {
        auto block = ClientInstance::get()->getBlockSource()->getBlock({ vec.x, i, vec.z });
        blocksUntilZero.push_back(block);
    }

    for (auto block : blocksUntilZero)
    {
        if (block->toLegacy()->getBlockId() != 0) return false;
    }

    return true;
}

glm::vec3 BlockUtils::findClosestBlockToPos(glm::vec3 pos)
{
    glm::vec3 closestBlock = glm::vec3(FLT_MAX, FLT_MAX, FLT_MAX);
    float closestDist = FLT_MAX;

    for (int x = pos.x - 5; x < pos.x + 5; x++)
        for (int y = pos.y - 5; y < pos.y + 5; y++)
            for (int z = pos.z - 5; z < pos.z + 5; z++)
            {
                auto blockPos = glm::vec3(x, y, z);
                Block* block = ClientInstance::get()->getBlockSource()->getBlock(blockPos);

                if (isGoodBlock(blockPos)) {
                    if (isGoodBlock(blockPos + glm::vec3(0, 1, 0)) && isGoodBlock(blockPos + glm::vec3(0, 2, 0)))
                    {
                        float distance = glm::distance(pos, blockPos);
                        if (distance < closestDist) {
                            closestDist = distance;
                            closestBlock = blockPos;
                        }
                    }
                }
            }

    if (closestBlock.x != FLT_MAX && closestBlock.y != FLT_MAX && closestBlock.z != FLT_MAX) {
        spdlog::info("Closest block to ({}, {}, {}) is at ({}, {}, {})", pos.x, pos.y, pos.z, closestBlock.x, closestBlock.y, closestBlock.z);
    }
    else {
        spdlog::info("No blocks found near ({}, {}, {})", pos.x, pos.y, pos.z);
    }

    return closestBlock;
}

int BlockUtils::getBlockPlaceFace(glm::ivec3 blockPos)
{
    for (auto& [face, offset] : blockFaceOffsets)
        if (!isAirBlock(blockPos + glm::ivec3(offset))) return face;
    return -1;
}

int BlockUtils::getExposedFace(glm::ivec3 blockPos)
{
    static std::vector<glm::ivec3> offsetList = {
        glm::ivec3(0, -1, 0),
        glm::ivec3(0, 1, 0),
        glm::ivec3(0, 0, -1),
        glm::ivec3(0, 0, 1),
        glm::ivec3(-1, 0, 0),
        glm::ivec3(1, 0, 0),
    };
    for (int i = 0; i < offsetList.size(); i++) {
        if (isAirBlock(blockPos + offsetList[i])) return i;
    }
    return -1;
}

bool BlockUtils::isAirBlock(glm::ivec3 blockPos)
{
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return false;
    Block* block = ClientInstance::get()->getBlockSource()->getBlock(blockPos);
    if (!block) return true;
    BlockLegacy* legacy = block->toLegacy();
    if (!legacy) return true;

    // Use BlockLegacy::isAir() which now correctly handles modern blocks
    // (campfire, soul campfire, etc.) that have legacy ID 0 but are NOT air
    if (!legacy->isAir()) return false;

    // Also treat liquids (water/lava, legacy IDs 8-11) as non-air for placement purposes
    int blockId = legacy->getBlockId();
    bool isLiquid = (8 <= blockId && blockId <= 11);
    if (isLiquid) return false;

    return true;
}

glm::ivec3 BlockUtils::getClosestPlacePos(glm::ivec3 pos, float distance)
{
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return pos;

    for (int i = 2; i < 6; i++) {
        glm::vec3 blockSel = pos + glm::ivec3(blockFaceOffsets[i]);
        if (isValidPlacePos(blockSel) && isAirBlock(blockSel)) return blockSel;
    }

    glm::vec3 playerPos = *player->getPos() - glm::vec3(0, PLAYER_HEIGHT + 1.f, 0);
    playerPos = glm::floor(playerPos);

    auto closestBlock = glm::vec3(INT_MAX, INT_MAX, INT_MAX);
    float closestDist = FLT_MAX;

    for (int x = pos.x - distance; x < pos.x + distance; x++)
        for (int y = pos.y - distance; y < pos.y + distance; y++)
            for (int z = pos.z - distance; z < pos.z + distance; z++)
            {
                auto blockSel = glm::vec3(x, y, z);
                if (isValidPlacePos(blockSel) && isAirBlock(blockSel)) {
                    float dist = glm::distance(playerPos, blockSel);
                    if (dist < closestDist) {
                        closestDist = dist;
                        closestBlock = blockSel;
                    }
                }
            }

    if (closestBlock.x != INT_MAX && closestBlock.y != INT_MAX && closestBlock.z != INT_MAX) {
        return closestBlock;
    }

    for (int i = 0; i < 1; i++) {
        glm::ivec3 blockSel = pos + glm::ivec3(blockFaceOffsets[i]);
        if (isValidPlacePos(blockSel)) return blockSel;
    }

    return { INT_MAX, INT_MAX, INT_MAX };
}

bool BlockUtils::isValidPlacePos(glm::ivec3 blockPos)
{
    return getBlockPlaceFace(blockPos) != -1;
}

void BlockUtils::placeBlock(glm::vec3 pos, int side)
{
    auto player = ClientInstance::get()->getLocalPlayer();
    glm::ivec3 blockPos = pos;
    if (side == -1) {
        side = getBlockPlaceFace(blockPos);
        if (side == -1) side = 1; // AirPlace fallback: fake face 1
    }

    glm::vec3 vec = blockPos;

    if (side != -1) vec += blockFaceOffsets[side] * 0.5f;

    HitResult* res = player->getLevel()->getHitResult();

    vec += blockFaceOffsets[side] * 0.5f;

    res->mBlockPos = vec;
    res->mFacing = side;

    res->mType = HitType::BLOCK;
    res->mIndirectHit = false;
    res->mRayDir = vec;
    res->mPos = blockPos;

    bool oldSwinging = player->isSwinging();
    int oldSwingProgress = player->getSwingProgress();
    player->getGameMode()->buildBlock(blockPos + glm::ivec3(blockFaceOffsets[side]) , side, true);
    player->setSwinging(oldSwinging);
    player->setSwingProgress(oldSwingProgress);

    vec += blockFaceOffsets[side] * 0.5f;

    res->mBlockPos = vec;
    res->mFacing = side;

    res->mType = HitType::BLOCK;
    res->mIndirectHit = false;
    res->mRayDir = vec;
    res->mPos = blockPos;
}

void BlockUtils::startDestroyBlock(glm::vec3 pos, int side)
{
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player || !player->getPos()) return;

    glm::ivec3 blockPos = pos;
    if (side == -1) side = getExposedFace(blockPos);
    if (side == -1) side = 1;

    HitResult* res = player->getLevel() ? player->getLevel()->getHitResult() : nullptr;
    if (!res) return;

    // Раньше сюда писался vec3 с половинными смещениями по грани, который
    // потом присваивался в glm::ivec3 mBlockPos: усечение к нулю сдвигало
    // хит-результат на СОСЕДНИЙ блок (например, по -Z на единицу). Ванильный
    // оверлей трещин и ESP-боксы по HitResult рисовались не на том блоке,
    // который реально ломался. Теперь честно: блок — сам блок, точка
    // попадания — на грани (clickPosOffsets), луч — от глаз к точке.
    glm::vec3 hitPoint = glm::vec3(blockPos) + clickPosOffsets[side];

    res->mBlockPos = blockPos;
    res->mFacing = static_cast<unsigned char>(side);
    res->mType = HitType::BLOCK;
    res->mIndirectHit = false;
    res->mPos = hitPoint;
    res->mStartPos = *player->getPos() + glm::vec3(0.f, 1.62f, 0.f);
    glm::vec3 dir = hitPoint - res->mStartPos;
    float len = glm::length(dir);
    res->mRayDir = len > 1e-5f ? dir / len : glm::vec3(0.f, 0.f, 1.f);

    bool isDestroyedOut = false;
    player->getGameMode()->startDestroyBlock(&blockPos, side, isDestroyedOut);
}

static constexpr int AIR_RUNTIME_ID = 3690217760;

void BlockUtils::clearBlock(const glm::ivec3& pos)
{
    setBlock(pos, AIR_RUNTIME_ID);
}

void BlockUtils::setBlock(const glm::ivec3& pos, Block* block) {
    ClientInstance::get()->getBlockSource()->setBlock(pos, block);
}

void BlockUtils::setBlock(const glm::ivec3& pos, unsigned int runtimeId) {
    Block* oldBlock = ClientInstance::get()->getBlockSource()->getBlock(pos);
    std::shared_ptr<UpdateBlockPacket> p = MinecraftPackets::createPacket<UpdateBlockPacket>();
    p->mPos = pos;
    p->mLayer = UpdateBlockPacket::BlockLayer::Standard;
    p->mUpdateFlags = BlockUpdateFlag::Priority;
    p->mBlockRuntimeId = runtimeId;
    PacketUtils::sendToSelf(p);
    Block* newBlock = ClientInstance::get()->getBlockSource()->getBlock(pos);

    if (oldBlock == newBlock)
    {
        spdlog::warn("setBlock operation failed, block at ({}, {}, {}) is still the same [rtid: {}]", pos.x, pos.y, pos.z, runtimeId);
    }

    auto holder = nes::make_holder<BlockChangedEvent>(pos, newBlock, oldBlock, 0, ClientInstance::get()->getLocalPlayer());
    gFeatureManager->mDispatcher->trigger(holder);
}

void BlockUtils::destroyBlock(glm::vec3 pos, int side, bool useTransac)
{
    auto player = ClientInstance::get()->getLocalPlayer();
    glm::ivec3 blockPos = pos;
    if (side == -1) side = getBlockPlaceFace(blockPos);

    if (!useTransac)
    {
        bool oldSwinging = player->isSwinging();
        int oldSwingProgress = player->getSwingProgress();

        player->getGameMode()->destroyBlock(&blockPos, side);
        player->getGameMode()->stopDestroyBlock(blockPos);

        player->setSwinging(oldSwinging);
        player->setSwingProgress(oldSwingProgress);
        spdlog::info("Destroyed block at ({}, {}, {}) [using game mode]", blockPos.x, blockPos.y, blockPos.z);
        return;
    }

    auto actionPkt = MinecraftPackets::createPacket<PlayerActionPacket>();
    actionPkt->mPos = blockPos;
    actionPkt->mResultPos = blockPos;
    actionPkt->mFace = side;
    actionPkt->mAction = PlayerActionType::StopDestroyBlock;
    actionPkt->mRuntimeId = player->getRuntimeID();
    actionPkt->mtIsFromServerPlayerMovementSystem = false;

    PacketUtils::queueSend(actionPkt);
    auto pkt = MinecraftPackets::createPacket<InventoryTransactionPacket>();

    auto cit = std::make_unique<ItemUseInventoryTransaction>();
    cit->mActionType = ItemUseInventoryTransaction::ActionType::Destroy;
    int slot = player->getSupplies()->mSelectedSlot;
    cit->mSlot = slot;
    cit->mItemInHand = NetworkItemStackDescriptor(*player->getSupplies()->getContainer()->getItem(slot));
    cit->mBlockPos = blockPos;
    cit->mFace = side;
    cit->mTargetBlockRuntimeId = 0x92;
    cit->mPlayerPos = *player->getPos();

    cit->mClickPos = glm::vec3(0, 0, 0);
    pkt->mTransaction = std::move(cit);
    PacketUtils::queueSend(pkt, false);
    clearBlock(blockPos);
    spdlog::info("Destroyed block at ({}, {}, {}) [using transac]", blockPos.x, blockPos.y, blockPos.z);
}

bool BlockUtils::isMiningPosition(glm::ivec3 blockPos) {
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player) return false;

    // Без OreMiner просто проверяем текущий прогресс
    if (0 < player->getGameMode()->mBreakProgress && player->getLevel()->getHitResult()->mBlockPos == blockPos) 
        return true;

    return false;
}

std::vector<ChunkPos> BlockUtils::getChunkList(const glm::ivec3 min, const glm::ivec3 max)
{
    std::vector<ChunkPos> chunks;
    for (int x = min.x; x < max.x; x += 16)
        for (int y = min.y; y < max.y; y += 16)
            for (int z = min.z; z < max.z; z += 16)
                chunks.emplace_back(BlockPos(x, y, z));

    return chunks;
}