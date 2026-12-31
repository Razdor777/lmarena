#include "OreMinerV2.hpp"

#include <Features/Command/Commands/TeleportCommand.hpp>
#include <Features/FeatureManager.hpp>

#include <SDK/Minecraft/Actor/Actor.hpp>
#include <SDK/Minecraft/Actor/GameMode.hpp>
#include <SDK/Minecraft/Actor/Components/StateVectorComponent.hpp>
#include <SDK/Minecraft/ClientInstance.hpp>
#include <SDK/Minecraft/Inventory/Item.hpp>
#include <SDK/Minecraft/Inventory/ItemStack.hpp>
#include <SDK/Minecraft/Inventory/PlayerInventory.hpp>
#include <SDK/Minecraft/Network/LoopbackPacketSender.hpp>
#include <SDK/Minecraft/Network/MinecraftPackets.hpp>
#include <SDK/Minecraft/Network/Packets/CommandRequestPacket.hpp>
#include <SDK/Minecraft/Network/Packets/InventoryTransactionPacket.hpp>
#include <SDK/Minecraft/Network/Packets/MobEquipmentPacket.hpp>
#include <SDK/Minecraft/Network/Packets/MovePlayerPacket.hpp>
#include <SDK/Minecraft/Network/Packets/PlayerActionPacket.hpp>
#include <SDK/Minecraft/Network/Packets/PlayerAuthInputPacket.hpp>
#include <SDK/Minecraft/World/BlockLegacy.hpp>
#include <SDK/Minecraft/World/BlockSource.hpp>
#include <SDK/Minecraft/World/Chunk/LevelChunk.hpp>
#include <SDK/Minecraft/World/Chunk/SubChunkBlockStorage.hpp>

#include <Utils/FileUtils.hpp>
#include <Utils/GameUtils/ChatUtils.hpp>
#include <Utils/GameUtils/ItemUtils.hpp>
#include <Utils/GameUtils/PacketUtils.hpp>
#include <Utils/MiscUtils/BlockUtils.hpp>
#include <Utils/MiscUtils/ColorUtils.hpp>
#include <Utils/MiscUtils/CommandUtils.hpp>
#include <Utils/MiscUtils/MathUtils.hpp>
#include <Utils/MiscUtils/RenderUtils.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <map>
#include <queue>
#include <sstream>

// =============================================================
// СКРЫТОЕ — без настроек, всегда включено (в .hpp ничего нет)
// =============================================================
//
//  1. "/heal" раз в 5 минут, пока модуль включён (первый — через 5 минут).
//  2. Сторож координат. Копали на 8931 13 9313 — и вдруг стоим на 383 67 312
//     (сервер кинул на спавн, смерть, смена мира...). Тогда:
//       - пауза: ничего не копаем, проверку текущего блока бросаем;
//       - через 1.5 с "/rtp" и ждём, пока он перекинет (до 20 с, 3 попытки);
//       - ".tp ~ 10 ~": вниз на y=10, x и z те же — так же, как .tp (цепочка
//         телепорт-пакетов + клиент туда же);
//       - скан заново — и копаем дальше.
//     Скачок — сдвиг больше 100 блоков за тик (столько не пройти и не
//     пролететь). Свои прыжки (переезд, спуск) и ручной .tp — не скачок. Если
//     /rtp только что набрали руками, сразу спуск: второй /rtp не шлём.
// Именованное пространство, не анонимное: при unity-сборке (CMAKE_UNITY_BUILD)
// соседние .cpp склеиваются в один, и анонимные chunkOf/since/... сталкивались
// с одноимёнными функциями других файлов (OreMiner.cpp). Снаружи — только
// с префиксом OreMinerV2Impl::.
namespace OreMinerV2Impl {
constexpr uint64_t kHealEveryMs = 5ull * 60ull * 1000ull;
constexpr float kJumpDist = 100.f;      // за один тик столько не пройти
constexpr uint64_t kJumpPauseMs = 1500; // скачок -> пауза -> /rtp
constexpr uint64_t kRtpWaitMs = 20000;  // столько ждём телепорт от /rtp
constexpr int kRtpTries = 3;
constexpr uint64_t kRtpRecentMs = 60000; // /rtp ушёл недавно -> скачок от него
constexpr float kDownY = 10.f;          // ".tp ~ 10 ~"
constexpr uint64_t kDownMinMs = 800;    // после rtp: дать прийти чанкам...
constexpr uint64_t kDownMaxMs = 6000;   // ...но не дольше
constexpr uint64_t kResumeMs = 500;     // после спуска: откат успевает прийти
constexpr uint64_t kQuietMs = 2000;     // после своих прыжков скачки не ловим
constexpr uint64_t kManualTpMs = 3000;  // ручной .tp — не скачок
// Во время переезда наши прыжки — не больше 300 бл. (kHopDistance), откат
// сервера — туда же, назад. Всё, что больше 1.5 прыжка, — сервер сам перекинул
// игрока (/rtp, спавн, смерть): переезд отменяется, дальше работает сторож
// координат.
constexpr float kExternalJump = 450.f;

enum class Recover { None, Pause, WaitRtp, Down, Resume };

struct HiddenState {
  uint64_t nextHealAt = 0;
  bool havePos = false;
  glm::vec3 lastPos{};       // позиция в конце прошлого тика
  uint64_t quietUntil = 0;   // свои телепорты: сдвиг скачком не считается
  std::atomic<uint64_t> rtpSentAt{0}; // когда ушёл "/rtp" (наш или руками)
  Recover phase = Recover::None;
  uint64_t phaseAt = 0;      // когда следующий шаг (или конец ожидания)
  uint64_t phaseStart = 0;
  glm::vec3 jumpFrom{}, jumpTo{};
  glm::vec3 rtpFrom{};       // где стояли, когда отправили /rtp
  int rtpTries = 0;
};
HiddenState sHidden;

uint64_t since(uint64_t now, uint64_t t) { return now > t ? now - t : 0; }

std::string fmtPos(const glm::vec3 &p) {
  return fmt::format("{} {} {}", static_cast<int>(std::floor(p.x)),
                     static_cast<int>(std::floor(p.y)),
                     static_cast<int>(std::floor(p.z)));
}

// Чанк, в котором стоит точка (floor: ChunkPos(vec3) режет к нулю и на
// минусовых координатах ошибается на чанк).
ChunkPos chunkOf(const glm::vec3 &p) {
  return ChunkPos(static_cast<int>(std::floor(p.x)) >> 4,
                  static_cast<int>(std::floor(p.z)) >> 4);
}

void hiddenReset(uint64_t now) {
  auto &h = sHidden;
  h.nextHealAt = now + kHealEveryMs;
  h.havePos = false;
  h.quietUntil = 0;
  h.phase = Recover::None;
  h.rtpTries = 0;
}

// Свой телепорт (переезд закончен и т.п.): точка отсчёта — новая позиция,
// поздний откат сервера скачком не считается.
void hiddenQuiet(uint64_t until) {
  sHidden.quietUntil = (std::max)(sHidden.quietUntil, until);
  sHidden.havePos = false;
}

void hiddenRtpSent(uint64_t now) { sHidden.rtpSentAt.store(now); }

// Свой прыжок переезда: точка отсчёта — куда телепортнулись. Иначе сторож
// принял бы 300-блочный прыжок за «сервер перекинул».
void hiddenOwnHop(const glm::vec3 &to) {
  sHidden.lastPos = to;
  sHidden.havePos = true;
}

bool hiddenRecovering() { return sHidden.phase != Recover::None; }

// /rtp ушёл (наш или руками), но телепорт ещё не пришёл: Auto Relocate в это
// время не начинает переезд, иначе он утащит игрока раньше, чем сервер
// перекинет, и «пауза» не успеет сработать.
bool hiddenRtpPending(uint64_t now) {
  const uint64_t at = sHidden.rtpSentAt.load();
  return at != 0 && since(now, at) < kRtpWaitMs;
}

std::string hiddenStatus(uint64_t now) {
  const auto &h = sHidden;
  switch (h.phase) {
  case Recover::Pause:
    return fmt::format("Position jumped! /rtp in {:.1f}s",
                       static_cast<double>(since(h.phaseAt, now)) / 1000.0);
  case Recover::WaitRtp:
    return fmt::format("Waiting for /rtp (try {}/{})", h.rtpTries, kRtpTries);
  case Recover::Down:
    return "RTP done, going down to y=10";
  case Recover::Resume:
    return "At y=10, resuming";
  default:
    return {};
  }
}

void hiddenLog(OreMinerV2 &m, const std::string &line) {
  spdlog::info("[OreMinerV2] {}", line);
  if (m.mDebug.mValue && m.debugOpenFile()) {
    m.mDbgFile << "# " << OreMinerV2::clockString() << ' ' << line << '\n';
    m.mDbgFile.flush();
  }
}

void sendRtp(OreMinerV2 &m, const glm::vec3 &pos, uint64_t now) {
  auto &h = sHidden;
  h.rtpTries++;
  h.rtpFrom = pos;
  h.phase = Recover::WaitRtp;
  h.phaseStart = now;
  h.phaseAt = now + kRtpWaitMs;
  CommandUtils::executeCommand("/rtp");
  hiddenLog(m, fmt::format("/rtp (попытка {}/{}) с {}", h.rtpTries, kRtpTries,
                           fmtPos(pos)));
}

void startRecovery(OreMinerV2 &m, const glm::vec3 &from, const glm::vec3 &to,
                   uint64_t now) {
  auto &h = sHidden;
  // Сторож главнее Auto Relocate: если в этот момент шёл переезд, он
  // отменяется — сначала пауза, /rtp и спуск, а не прыжки дальше.
  const bool wasRelocating = m.mRelocating.load();
  m.abortCheck();
  m.cancelRelocation();
  m.mRelocateNow.clear();
  m.mState = OreMinerV2::MineState::Idle;
  m.mCurrentCluster.clear();
  m.mCurrentClusterIdx = 0;
  m.mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
  m.mMinedPositions.clear(); // то место далеко, его блоки больше не нужны
  m.mPauseUntil = 0;
  m.mNoDropStreak = m.mStreakLevel = 0;
  m.mSinceLastDrop.clear();
  m.resetScan();
  m.mRelocating.store(true); // откаты сервера не глотаем, пока чиним

  h.jumpFrom = from;
  h.jumpTo = to;
  h.rtpTries = 0;
  h.phaseStart = now;
  // /rtp только что набрали (руками или мы) — это его телепорт: сразу вниз.
  const bool byRtp = since(now, h.rtpSentAt.load()) < kRtpRecentMs;
  h.rtpSentAt.store(0);
  const int dist = static_cast<int>(glm::distance(from, to));
  if (byRtp) {
    h.phase = Recover::Down;
    h.phaseAt = now + kDownMinMs;
    hiddenLog(m, fmt::format("rtp: {} -> {} ({} бл.), вниз на y=10",
                             fmtPos(from), fmtPos(to), dist));
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §bRTP§7: {} -> {}. Спускаюсь на y=10 и копаю дальше",
        fmtPos(from), fmtPos(to)));
  } else {
    h.phase = Recover::Pause;
    h.phaseAt = now + kJumpPauseMs;
    hiddenLog(m, fmt::format("скачок позиции: {} -> {} ({} бл.), пауза, /rtp",
                             fmtPos(from), fmtPos(to), dist));
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §eПозицию резко сменило§7: {} -> {}.{} Пауза, потом "
        "§f/rtp§7 и вниз на y=10",
        fmtPos(from), fmtPos(to),
        wasRelocating ? " §cПереезд отменён." : ""));
  }
}

void finishRecovery(OreMinerV2 &m, const glm::vec3 &pos, uint64_t now,
                    bool ok) {
  auto &h = sHidden;
  h.phase = Recover::None;
  m.mRelocating.store(false);
  m.resetScan();       // центр скана — новое место
  m.mLastBusyAt = now; // Idle Time — заново
  hiddenQuiet(now + kQuietMs);
  if (ok) {
    hiddenLog(m, fmt::format("на месте: {}, копаю", fmtPos(pos)));
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §aНа месте§7 ({}) — копаю дальше", fmtPos(pos)));
  } else {
    hiddenLog(m, fmt::format("/rtp не перекинул ({} попытки), копаю на {}",
                             h.rtpTries, fmtPos(pos)));
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §c/rtp не перекинул§7 ({} попытки) — копаю здесь",
        h.rtpTries));
  }
}

// Раз в тик, до всего остального. true — в этом тике модуль не сканирует и
// не копает (идёт восстановление после скачка).
bool hiddenTick(OreMinerV2 &m, Actor *player, uint64_t now) {
  auto &h = sHidden;
  if (now >= h.nextHealAt) {
    h.nextHealAt = now + kHealEveryMs;
    CommandUtils::executeCommand("/heal");
  }

  const glm::vec3 pos = *player->getPos();
  if (h.phase == Recover::None) {
    // Пока идёт переезд, свои прыжки (до 300 бл.) и откаты сервера — не
    // скачок; а вот /rtp или спавн (больше 450 бл.) — скачок, переезд
    // отменяется.
    const bool relocating = m.mRelocating.load();
    const bool ownMove =
        now < h.quietUntil ||
        (!relocating &&
         since(now, TeleportCommand::sLastUse.load()) < kManualTpMs);
    const float jumpDist = relocating ? kExternalJump : kJumpDist;
    if (h.havePos && !ownMove && glm::distance(pos, h.lastPos) > jumpDist)
      startRecovery(m, h.lastPos, pos, now);
    h.lastPos = pos;
    h.havePos = true;
    return h.phase != Recover::None;
  }

  h.lastPos = pos;
  h.havePos = true;
  m.mRelocating.store(true); // смена измерения и т.п. могли сбросить
  switch (h.phase) {
  case Recover::Pause:
    if (now >= h.phaseAt)
      sendRtp(m, pos, now);
    return true;

  case Recover::WaitRtp:
    if (glm::distance(pos, h.rtpFrom) > kJumpDist) {
      h.rtpSentAt.store(0);
      h.phase = Recover::Down;
      h.phaseStart = now;
      h.phaseAt = now + kDownMinMs;
      hiddenLog(m, fmt::format("rtp -> {}, вниз на y=10", fmtPos(pos)));
      return true;
    }
    if (now < h.phaseAt)
      return true;
    if (h.rtpTries < kRtpTries) {
      sendRtp(m, pos, now);
      return true;
    }
    finishRecovery(m, pos, now, false);
    return false;

  case Recover::Down: {
    if (now < h.phaseAt)
      return true;
    if (!m.chunksReadyAround(pos, 1) && since(now, h.phaseStart) < kDownMaxMs)
      return true;
    if (pos.y > kDownY + 3.f) {
      // ".tp ~ 10 ~": как TeleportCommand — телепорт-пакеты по Step
      // Distance до точки, потом сам клиент туда же.
      const glm::vec3 to(pos.x, kDownY, pos.z);
      m.straightLineTP(pos, to, true);
      player->setPosition(to);
      if (auto sv = player->getStateVectorComponent())
        sv->mVelocity = glm::vec3(0.f);
      h.lastPos = to;
      hiddenLog(m, fmt::format("вниз: {} -> {}", fmtPos(pos), fmtPos(to)));
    }
    h.phase = Recover::Resume;
    h.phaseAt = now + kResumeMs;
    return true;
  }

  case Recover::Resume:
    if (now < h.phaseAt)
      return true;
    finishRecovery(m, pos, now, true);
    return false;

  default:
    return false;
  }
}
} // namespace OreMinerV2Impl

// =============================================================
// REACH — обычная копка 60 блоков; Bot ищет по всей загруженной дальности
// =============================================================

float OreMinerV2::mineReach() const {
  return mBot.mValue ? kBotMineReach : kMineReach;
}

int OreMinerV2::scanRings() const {
  return mBot.mValue ? kBotScanRings : kScanRings;
}

// =============================================================
// ENABLED BLOCK IDS
// =============================================================

std::vector<int> OreMinerV2::getEnabledBlockIds() {
  std::vector<int> ids;
  if (mCoal.mValue) {
    ids.push_back(COAL_ORE_ID);
    ids.push_back(DEEPSLATE_COAL_ORE_ID);
  }
  if (mIron.mValue)
    ids.push_back(IRON_ORE_ID);
  if (mGold.mValue)
    ids.push_back(GOLD_ORE_ID);
  if (mDiamond.mValue) {
    ids.push_back(DIAMOND_ORE_ID);
    ids.push_back(DEEPSLATE_DIAMOND_ORE_ID);
  }
  if (mEmerald.mValue) {
    ids.push_back(EMERALD_ORE_ID);
    ids.push_back(DEEPSLATE_EMERALD_ORE_ID);
  }
  return ids;
}

// То же без выделения памяти — для сканера, рендера и событий блоков.
bool OreMinerV2::isEnabledOre(int id) const {
  switch (getOreType(id)) {
  case OreType::Coal:
    return mCoal.mValue;
  case OreType::Iron:
    return mIron.mValue;
  case OreType::Gold:
    return mGold.mValue;
  case OreType::Diamond:
    return mDiamond.mValue;
  case OreType::Emerald:
    return mEmerald.mValue;
  default:
    return false;
  }
}

// Руда, добавленная событием блока: помним её в списке подчанка, чтобы
// следующее чтение этого подчанка сканером убрало её, если она пропала.
void OreMinerV2::noteSubOre(const BlockPos &pos) {
  auto &list = mSubOres[subKeyOf(pos.x >> 4, pos.z >> 4, pos.y >> 4)];
  if (std::find(list.begin(), list.end(), pos) == list.end())
    list.push_back(pos);
}

// =============================================================
// SCAN — reset
// =============================================================

void OreMinerV2::resetScan() {
  mFoundBlocks.clear();
  mFilteredBlocks.clear();
  mBlacklistedPositions.clear();
  mPatternBlocks.clear();
  mSubOres.clear();
  invalidateNearest();
  mScanComplete = false;
  mPassMissing = 0;
  mScanStartedAt = static_cast<uint64_t>(NOW);
  mScanDirty = false;
  mLastClusterUpdate = 0;
  mStepsCount = 0;
  mSteps = 1;
  mDirectionIndex = 0;
  mSubChunkIndex = 0;
  mOutOfReach = 0;

  auto player = ClientInstance::get()->getLocalPlayer();
  if (player) {
    mSearchCenter = OreMinerV2Impl::chunkOf(*player->getPos());
    mCurrentChunkPos = mSearchCenter;
  }
}

// =============================================================
// SCAN — spiral advance
// =============================================================

void OreMinerV2::moveToNext() {
  if (!ClientInstance::get()->getLevelRenderer()) {
    resetScan();
    return;
  }

  auto player = ClientInstance::get()->getLocalPlayer();
  if (!player)
    return;
  auto blockSource = ClientInstance::get()->getBlockSource();

  static const std::vector<std::pair<int, int>> dirs = {
      {1, 0}, {0, 1}, {-1, 0}, {0, -1}};

  size_t numSub =
      (blockSource->getBuildHeight() - blockSource->getBuildDepth()) / 16;
  if (numSub - 1 > static_cast<size_t>(mSubChunkIndex)) {
    mSubChunkIndex++;
    return;
  }

  mCurrentChunkPos.x += dirs[mDirectionIndex].first;
  mCurrentChunkPos.y += dirs[mDirectionIndex].second;

  mStepsCount++;
  if (mStepsCount >= mSteps) {
    mStepsCount = 0;
    mDirectionIndex = (mDirectionIndex + 1) % static_cast<int>(dirs.size());
    if (mDirectionIndex % 2 == 0)
      mSteps++;
  }
  mSubChunkIndex = 0;
}

// =============================================================
// SCAN — process one sub-chunk
// =============================================================

bool OreMinerV2::processSub(ChunkPos processChunk, int index) {
  auto ci = ClientInstance::get();
  if (!ci->getLevelRenderer())
    return false;
  auto blockSource = ci->getBlockSource();
  if (!blockSource)
    return false;

  LevelChunk *chunk = blockSource->getChunk(processChunk);
  if (!chunk)
    return false;
  // Подчанков у чанка может быть меньше, чем по высоте мира: раньше индекс не
  // проверялся, и чтение шло за конец массива (мусорный указатель).
  auto *subChunks = chunk->getSubChunks();
  if (!subChunks || index < 0 || index >= static_cast<int>(subChunks->size()))
    return false;
  const SubChunk &subChunk = (*subChunks)[index];
  SubChunkBlockStorage *reader = subChunk.blockReadPtr;
  if (!reader)
    return false;

  markChunkScanned(processChunk);

  // Включённые руды — маленьким массивом: сравнение на каждый из 4096 блоков
  // без выделений и без поиска по вектору.
  int ids[8];
  int idCount = 0;
  for (int id : {COAL_ORE_ID, DEEPSLATE_COAL_ORE_ID, IRON_ORE_ID, GOLD_ORE_ID,
                 DIAMOND_ORE_ID, DEEPSLATE_DIAMOND_ORE_ID, EMERALD_ORE_ID,
                 DEEPSLATE_EMERALD_ORE_ID})
    if (isEnabledOre(id))
      ids[idCount++] = id;

  const int baseX = processChunk.x * 16;
  const int baseZ = processChunk.y * 16;
  const int baseY = static_cast<int>(subChunk.subchunkIndex) * 16;
  const bool onlyExposed = mOnlyExposedOres.mValue;
  std::vector<BlockPos> ores; // руды этого подчанка сейчас
  bool changed = false;

  for (uint16_t x = 0; x < 16; x++) {
    for (uint16_t z = 0; z < 16; z++) {
      for (uint16_t y = 0; y < 16; y++) {
        const uint16_t eid = static_cast<uint16_t>((x * 0x10 + z) * 0x10 + y);
        const Block *found = reader->getElement(eid);
        if (!found || !found->mLegacy)
          continue;
        const int bid = found->mLegacy->getBlockId();
        bool wanted = false;
        for (int i = 0; i < idCount; i++)
          if (ids[i] == bid) {
            wanted = true;
            break;
          }
        if (!wanted)
          continue; // воздух, камень и т.д. — ни одного поиска в таблицах

        BlockPos pos;
        pos.x = baseX + x;
        pos.y = baseY + y;
        pos.z = baseZ + z;
        // В память шаблонов — до чёрного списка и Only Exposed: повтор фигуры
        // по чанкам улика независимо от того, копаем мы этот блок или нет.
        rememberOre(pos, false);
        if (mBlacklistedPositions.contains(pos))
          continue;
        if (onlyExposed && BlockUtils::getExposedFace(pos) == -1)
          continue;

        ores.push_back(pos);
        if (!mFoundBlocks.contains(pos)) {
          mFoundBlocks[pos] = {found, AABB(pos, glm::vec3(1.f, 1.f, 1.f)),
                               getOreColor(bid)};
          changed = true;
        }
      }
    }
  }

  // Что было в этом подчанке прошлый раз, а теперь нет (выкопано, оказалось
  // камнем, ушло в чёрный список) — из найденного вон.
  const uint64_t key =
      subKeyOf(processChunk.x, processChunk.y, subChunk.subchunkIndex);
  auto prev = mSubOres.find(key);
  if (prev != mSubOres.end()) {
    for (const BlockPos &p : prev->second) {
      if (std::find(ores.begin(), ores.end(), p) != ores.end())
        continue;
      if (mFoundBlocks.erase(p)) {
        mFilteredBlocks.erase(p);
        changed = true;
      }
    }
    if (ores.empty())
      mSubOres.erase(prev);
    else
      prev->second = std::move(ores);
  } else if (!ores.empty()) {
    mSubOres.emplace(key, std::move(ores));
  }

  if (changed) {
    mScanDirty = true;
    invalidateNearest();
  }
  return true;
}

void OreMinerV2::tryProcessSub(bool &ok, ChunkPos chunk, int index) {
  TRY_CALL([&]() {
    if (processSub(chunk, index))
      ok = true;
  });
}

// =============================================================
// CLUSTER — BFS (same ore type)
// =============================================================

std::vector<BlockPos>
OreMinerV2::getCluster(const BlockPos &startPos,
                       const std::unordered_map<BlockPos, FoundBlock> &blocks) {
  std::vector<BlockPos> cluster;
  std::unordered_set<BlockPos> visited;
  std::queue<BlockPos> queue;

  auto it = blocks.find(startPos);
  if (it == blocks.end())
    return cluster;

  int startId = it->second.block->mLegacy->getBlockId();

  queue.push(startPos);
  visited.insert(startPos);

  static const BlockPos nbr[] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                 {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};

  while (!queue.empty()) {
    BlockPos cur = queue.front();
    queue.pop();
    cluster.push_back(cur);

    for (auto &d : nbr) {
      BlockPos n = {cur.x + d.x, cur.y + d.y, cur.z + d.z};
      if (visited.contains(n))
        continue;
      auto nit = blocks.find(n);
      if (nit == blocks.end())
        continue;
      if (!isSameOreType(startId, nit->second.block->mLegacy->getBlockId()))
        continue;
      visited.insert(n);
      queue.push(n);
    }
  }
  return cluster;
}

// =============================================================
// CLUSTER — rebuild filtered map (ore-specific size ranges)
// =============================================================

void OreMinerV2::updateClusters() {
  mFilteredBlocks.clear();
  mPatternBlocks.clear();

  const bool usePattern = mPatternFilter.mValue;
  if (usePattern)
    prunePatternMemory();

  std::unordered_set<BlockPos> processed;

  for (auto &[pos, fb] : mFoundBlocks) {
    if (processed.contains(pos))
      continue;
    if (mBlacklistedPositions.contains(pos))
      continue;

    int bid = fb.block->mLegacy->getBlockId();
    OreType type = getOreType(bid);
    if (type == OreType::None)
      continue;

    auto cluster = getCluster(pos, mFoundBlocks);
    for (auto &cp : cluster)
      processed.insert(cp);

    if (mClusters.mValue) {
      int lo, hi;
      getClusterRange(type, lo, hi);
      const int sz = static_cast<int>(cluster.size());
      if (sz < lo || sz > hi)
        continue; // жила неправдоподобного размера — анти-xray фейк
    }

    bool bl = false;
    for (auto &cp : cluster)
      if (mBlacklistedPositions.contains(cp)) {
        bl = true;
        break;
      }
    if (bl)
      continue;

    // Шаблон анти-xray: блоки, чья фигура повторяется в соседних чанках, не
    // копаем совсем. Остаток кластера (настоящая жила, к которой прилип
    // кусок шаблона) копается как обычно — размер кластера считали выше
    // целиком, как и раньше.
    std::unordered_set<BlockPos> pattern;
    if (usePattern) {
      if (!patternReady(cluster)) {
        // Соседние чанки ещё не прочитаны — сравнить не с чем. Вернёмся к
        // кластеру при следующем пересчёте (не позже конца прохода сканера),
        // даже если новых руд больше не найдётся: раньше такой кластер так и
        // оставался непрочитанным, если он был последним найденным.
        mScanDirty = true;
        continue;
      }
      findPatternBlocks(cluster, pattern);
      for (auto &cp : pattern) {
        mPatternBlocks.insert(cp);
        if (mPatternSkipped.insert(cp).second && mDebug.mValue)
          mDbgPattern++;
      }
    }

    for (auto &cp : cluster) {
      if (pattern.contains(cp))
        continue;
      auto fit = mFoundBlocks.find(cp);
      if (fit != mFoundBlocks.end())
        mFilteredBlocks[cp] = fit->second;
    }
  }
  invalidateNearest();
}

// =============================================================
// PATTERN FILTER — фейки анти-xray повторяются от чанка к чанку
// =============================================================
//
// По логу Debug с сервера (4 сессии, 446 проверенных блоков): фейковые алмазы —
// это одна и та же фигура на одном и том же месте внутри чанка (x&15, y, z&15),
// повторённая в соседних чанках (там — вдоль X, у каждой «строки» чанков своя).
// 286 из 301 фейкового кластера нашлись точно такими же ещё в каком-нибудь
// чанке; из 121 настоящего блока на таком месте стоял один. Настоящие жилы
// случайные и так не повторяются — значит, повтор = фейк, и копать его, даже
// ради проверки, незачем.

void OreMinerV2::syncSpotsWorld() {
  const void *world = ClientInstance::get()->getBlockSource();
  if (world != mSpotsWorld) {
    mChunkSpots.clear();
    mSpotsWorld = world;
  }
}

void OreMinerV2::markChunkScanned(const ChunkPos &chunk) {
  mChunkSpots.try_emplace(chunkKeyOf(chunk.x, chunk.y));
}

// onlyScannedChunk: блок пришёл событием (сервер что-то обновил), а не со
// сканера — пишем, только если чанк уже сканировали, иначе «пустой» ключ
// выглядел бы как прочитанный чанк.
void OreMinerV2::rememberOre(const BlockPos &pos, bool onlyScannedChunk) {
  if (onlyScannedChunk) {
    auto it = mChunkSpots.find(chunkKeyOf(pos));
    if (it != mChunkSpots.end())
      it->second.insert(spotOf(pos));
    return;
  }
  mChunkSpots[chunkKeyOf(pos)].insert(spotOf(pos));
}

// Пока первый проход сканирования не закончен, соседние чанки могут быть ещё
// не прочитаны: фейк в них не с чем сравнить, и модуль копнул бы его вслепую.
// Поэтому до конца первого прохода кластер берём, только когда и по строке, и
// по столбцу (±2 чанка) прочитано хотя бы по 2 соседа.
bool OreMinerV2::patternReady(const std::vector<BlockPos> &cluster) const {
  if (mScanComplete)
    return true;
  std::unordered_set<uint64_t> checked;
  for (auto &p : cluster) {
    const int cx = p.x >> 4, cz = p.z >> 4;
    if (!checked.insert(chunkKeyOf(cx, cz)).second)
      continue;
    if (!mChunkSpots.contains(chunkKeyOf(cx, cz)))
      continue; // сам чанк сканер не читал — сравнивать всё равно не с чем
    int row = 0, col = 0;
    for (int d = -2; d <= 2; d++) {
      if (d == 0)
        continue;
      row += mChunkSpots.contains(chunkKeyOf(cx + d, cz)) ? 1 : 0;
      col += mChunkSpots.contains(chunkKeyOf(cx, cz + d)) ? 1 : 0;
    }
    if (row < 2 || col < 2)
      return false;
  }
  return true;
}

// Часть кластера в чанке C — шаблон, если на одной линии с C (та же строка
// или тот же столбец, до kPatternReach чанков) есть хотя бы kPatternMinChunks
// чанков, у каждого из которых руда стоит минимум на kPatternMinSpots тех же
// местах. Шаблонным считается блок, чьё место повторяется минимум в
// kPatternMinChunks из этих чанков. Требование «два соседа на ОДНОЙ линии»
// отсекает случайные совпадения с фигурой из другой строки чанков.
void OreMinerV2::findPatternBlocks(const std::vector<BlockPos> &cluster,
                                   std::unordered_set<BlockPos> &out) const {
  std::unordered_map<uint64_t, std::vector<BlockPos>> parts;
  for (auto &p : cluster)
    parts[chunkKeyOf(p)].push_back(p);

  for (auto &[key, ps] : parts) {
    if (static_cast<int>(ps.size()) < kPatternMinSpots)
      continue;
    const int cx = ps[0].x >> 4, cz = ps[0].z >> 4;
    for (int axis = 0; axis < 2; axis++) {
      const std::unordered_set<uint32_t> *hits[2 * kPatternReach] = {};
      int nh = 0;
      for (int d = -kPatternReach; d <= kPatternReach; d++) {
        if (d == 0)
          continue;
        auto it = mChunkSpots.find(axis == 0 ? chunkKeyOf(cx + d, cz)
                                             : chunkKeyOf(cx, cz + d));
        if (it == mChunkSpots.end() || it->second.empty())
          continue;
        int common = 0;
        for (auto &p : ps)
          common += it->second.contains(spotOf(p)) ? 1 : 0;
        if (common >= kPatternMinSpots)
          hits[nh++] = &it->second;
      }
      if (nh < kPatternMinChunks)
        continue;
      for (auto &p : ps) {
        const uint32_t s = spotOf(p);
        int n = 0;
        for (int i = 0; i < nh; i++)
          n += hits[i]->contains(s) ? 1 : 0;
        if (n >= kPatternMinChunks)
          out.insert(p);
      }
    }
  }
}

// Память о чанках растёт, пока летаешь; далёкие чанки для сравнения не нужны.
void OreMinerV2::prunePatternMemory() {
  if (mChunkSpots.size() <= 8192)
    return;
  auto player = ClientInstance::get()->getLocalPlayer();
  if (!player)
    return;
  const BlockPos pp = *player->getPos();
  const int pcx = pp.x >> 4, pcz = pp.z >> 4;
  std::erase_if(mChunkSpots, [&](const auto &kv) {
    const int cx = static_cast<int32_t>(static_cast<uint32_t>(kv.first >> 32));
    const int cz = static_cast<int32_t>(static_cast<uint32_t>(kv.first));
    return std::abs(cx - pcx) > 64 || std::abs(cz - pcz) > 64;
  });
}

// =============================================================
// CLUSTER — helpers
// =============================================================

void OreMinerV2::removeBlockIncremental(const BlockPos &pos) {
  mFoundBlocks.erase(pos);
  mFilteredBlocks.erase(pos);
  invalidateNearest();
}

void OreMinerV2::blacklistPositions(const std::vector<BlockPos> &positions) {
  for (auto &p : positions) {
    mBlacklistedPositions.insert(p);
    mFoundBlocks.erase(p);
    mFilteredBlocks.erase(p);
  }
  invalidateNearest();
}

std::vector<BlockPos>
OreMinerV2::findNearestCluster(glm::vec3 playerPos,
                               const std::unordered_set<BlockPos> &exclude) {
  const uint64_t now = static_cast<uint64_t>(NOW);
  // С углём в mFilteredBlocks бывают тысячи руд: полный обход на каждом тике
  // (да ещё с копией всей карты) — это заметные просадки FPS. 250 мс кэша
  // хватает: за это время ближайшая руда не убежит.
  if (mNearestValid && now - mNearestAt < kNearestCacheMs) {
    std::vector<BlockPos> alive;
    alive.reserve(mNearestCache.size());
    for (const BlockPos &p : mNearestCache)
      if (!exclude.contains(p) && !mBlacklistedPositions.contains(p))
        alive.push_back(p);
    if (!alive.empty())
      return alive; // уже сломанное в начало очереди не вернётся
    mNearestValid = false;
  }

  BlockPos nearestPos;
  float nearestDist = FLT_MAX;
  bool found = false;
  // Кластер берём, только если его ближний блок не дальше mineReach().
  // Остальные руды не трогаем — они ждут, пока игрок окажется ближе (Follow),
  // в статусе видно, сколько их «не достать». Ближе нечего — Auto Relocate.
  mOutOfReach = 0;

  for (auto &[pos, fb] : mFilteredBlocks) {
    if (exclude.contains(pos))
      continue;
    if (mBlacklistedPositions.contains(pos))
      continue;
    float d = glm::distance(playerPos, glm::vec3(pos) + glm::vec3(0.5f));
    if (d > mineReach()) {
      mOutOfReach++;
      continue;
    }
    if (d < nearestDist) {
      nearestDist = d;
      nearestPos = pos;
      found = true;
    }
  }
  if (!found)
    return {};

  // BFS прямо по mFilteredBlocks: копия всей карты на каждый вызов не нужна.
  std::vector<BlockPos> cluster;
  std::unordered_set<BlockPos> visited;
  std::queue<BlockPos> queue;
  const int startId = mFilteredBlocks[nearestPos].block->mLegacy->getBlockId();
  static const BlockPos nbr[] = {{1, 0, 0},  {-1, 0, 0}, {0, 1, 0},
                                 {0, -1, 0}, {0, 0, 1},  {0, 0, -1}};
  queue.push(nearestPos);
  visited.insert(nearestPos);
  while (!queue.empty()) {
    const BlockPos cur = queue.front();
    queue.pop();
    cluster.push_back(cur);
    for (const auto &d : nbr) {
      const BlockPos n = {cur.x + d.x, cur.y + d.y, cur.z + d.z};
      if (visited.contains(n))
        continue;
      auto nit = mFilteredBlocks.find(n);
      if (nit == mFilteredBlocks.end())
        continue;
      if (exclude.contains(n) || mBlacklistedPositions.contains(n))
        continue;
      if (!isSameOreType(startId, nit->second.block->mLegacy->getBlockId()))
        continue;
      visited.insert(n);
      queue.push(n);
    }
  }

  std::sort(cluster.begin(), cluster.end(),
            [&](const BlockPos &a, const BlockPos &b) {
              return glm::distance(playerPos, glm::vec3(a) + glm::vec3(0.5f)) <
                     glm::distance(playerPos, glm::vec3(b) + glm::vec3(0.5f));
            });

  mNearestCache = cluster;
  mNearestValid = true;
  mNearestAt = now;
  return cluster;
}

// =============================================================
// ENABLE / DISABLE
// =============================================================

// =============================================================
// DEBUG DUMP
// =============================================================
const char *OreMinerV2::oreTypeName(int blockId) {
  switch (getOreType(blockId)) {
  case OreType::Coal:
    return "coal";
  case OreType::Iron:
    return "iron";
  case OreType::Gold:
    return "gold";
  case OreType::Diamond:
    return "diamond";
  case OreType::Emerald:
    return "emerald";
  default:
    return "other";
  }
}

const char *OreMinerV2::verdictName(DropVerdict v) {
  switch (v) {
  case DropVerdict::Real:
    return "real";
  case DropVerdict::Fake:
    return "fake";
  case DropVerdict::NoDrop:
    return "nodrop";
  default:
    return "unknown";
  }
}

// Локальное время "ЧЧ:ММ:СС" — для глаз; колонка ms — для скриптов.
std::string OreMinerV2::clockString() {
  std::time_t t = std::time(nullptr);
  std::tm tmBuf{};
  localtime_s(&tmBuf, &t);
  char buf[16] = {};
  std::strftime(buf, sizeof(buf), "%H:%M:%S", &tmBuf);
  return buf;
}

// Сессию открывает/закрывает и тик, и рендер: кто первым увидел, что Debug
// переключили, тот и делает. Оба вызывают это под mMutex.
void OreMinerV2::syncDebugSession() {
  const bool want = mDebug.mValue;
  if (want && !mDebugWasOn)
    debugStart();
  else if (!want && mDebugWasOn)
    debugStop();
  mDebugWasOn = want;
}

// Новая сессия. Файл один и тот же (Dumps\OreMinerV2.txt), сессия — это
// заголовок с датой внутри него; сам заголовок пишется при первой строке.
void OreMinerV2::debugStart() {
  debugCloseFiles();

  mDebugDir = FileUtils::getJuzdexDir() + "Dumps\\";
  try {
    FileUtils::createDirectory(mDebugDir);
  } catch (const std::exception &e) {
    spdlog::error("[OreMinerV2][Debug] cannot create {}: {}", mDebugDir,
                  e.what());
  }

  std::time_t t = std::time(nullptr);
  std::tm tmBuf{};
  localtime_s(&tmBuf, &t);
  char stamp[32] = {};
  std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tmBuf);

  mDebugSession = stamp;
  mDbgFileFailed = false;
  mDbgSeenFailed = false;
  mDebugWritten.clear();
  mDebugRows = 0;
  mDbgReal = mDbgFake = mDbgNoDrop = mDbgUnknown = mDbgSkip = 0;
  mDbgPattern = 0;
  mDbgDist.clear();

  spdlog::info("[OreMinerV2][Debug] session {} -> {}OreMinerV2.txt",
               mDebugSession, mDebugDir);
  ChatUtils::displayClientMessage(
      "§7[OreMinerV2] §aDebug ON§7: каждый сломанный блок проверяется по "
      "дропу -> §fDumps\\OreMinerV2.txt");
}

void OreMinerV2::debugCloseFiles() {
  for (std::ofstream *f : {&mDbgFile, &mDbgSeenFile}) {
    if (f->is_open()) {
      f->flush();
      f->close();
    }
  }
}

void OreMinerV2::debugStop() {
  const bool wrote = mDbgFile.is_open();
  const bool wroteSeen = mDbgSeenFile.is_open();
  const DistAdvice advice = adviseMaxDistance(mDbgDist);
  if (wrote) {
    mDbgFile << "# итог: " << mDbgReal << " real, " << mDbgFake << " fake, "
             << mDbgNoDrop << " nodrop";
    if (mDbgUnknown > 0)
      mDbgFile << ", " << mDbgUnknown << " unknown";
    if (mDbgSkip > 0)
      mDbgFile << ", " << mDbgSkip << " skip";
    if (mDbgPattern > 0)
      mDbgFile << ", " << mDbgPattern << " pattern";
    mDbgFile << '\n';
    debugWriteDistanceSummary();
  }
  if (wroteSeen)
    spdlog::info("[OreMinerV2][Debug] {} seen blocks -> {}OreMinerV2_seen.txt",
                 mDebugRows, mDebugDir);
  debugCloseFiles();

  if (wrote) {
    spdlog::info("[OreMinerV2][Debug] {} real, {} fake, {} nodrop, {} unknown, "
                 "{} skipped -> {}OreMinerV2.txt",
                 mDbgReal, mDbgFake, mDbgNoDrop, mDbgUnknown, mDbgSkip,
                 mDebugDir);
    std::string extra =
        mDbgUnknown > 0 ? fmt::format(", {} unknown", mDbgUnknown) : "";
    if (mDbgPattern > 0)
      extra += fmt::format(", §b{} по шаблону§7", mDbgPattern);
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §fDebug сохранён: §a{} real§7, §c{} fake§7, §e{} "
        "nodrop§7{} -> §fDumps\\OreMinerV2.txt",
        mDbgReal, mDbgFake, mDbgNoDrop, extra));
    if (advice.ok)
      ChatUtils::displayClientMessage(fmt::format(
          "§7[OreMinerV2] §fДистанция: дальше §e{}§f бл. nodrop §e{} из {}§f, "
          "ближе — {} из {} (копаю до {:.0f})",
          advice.limit, advice.farNo, advice.farAll, advice.nearNo,
          advice.nearAll, mineReach()));
  } else if (wroteSeen) {
    ChatUtils::displayClientMessage(
        "§7[OreMinerV2] §fDebug OFF: ни один блок не проверен (Dump Seen -> "
        "§fDumps\\OreMinerV2_seen.txt§f)");
  } else if (mDbgPattern > 0) {
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §fDebug OFF: ни один блок не проверен (§b{} пропущено "
        "по шаблону§f), в файл ничего не записано",
        mDbgPattern));
  } else {
    ChatUtils::displayClientMessage(
        "§7[OreMinerV2] §fDebug OFF: ни один блок не проверен, в файл ничего "
        "не записано");
  }

  mDebugWritten.clear();
  mDebugRows = 0;
  mDebugDir.clear();
  mDebugSession.clear();
  mDbgDist.clear();
}

// Открыть общий файл на дозапись. Файла нет (или он пустой) — сначала
// легенда, что значат колонки; дальше каждый раз заголовок новой сессии.
bool OreMinerV2::openAppendLog(std::ofstream &f, const std::string &path,
                               const char *legend,
                               const std::string &session) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  const bool fresh = ec || size == 0;

  f.open(path, std::ios::out | std::ios::app);
  if (!f.is_open())
    return false;

  if (fresh)
    f << legend;
  else
    f << '\n'; // пустая строка между сессиями
  f << "# ===== " << session << " =====\n";
  f.flush();
  return true;
}

bool OreMinerV2::debugOpenFile() {
  if (mDbgFile.is_open())
    return true;
  if (mDebugDir.empty() || mDbgFileFailed)
    return false;

  const std::string path = mDebugDir + "OreMinerV2.txt";
  if (!openAppendLog(
          mDbgFile, path,
          "# OreMinerV2 Debug: x y z | руда | вердикт | d=дистанция | что "
          "упало | время\n"
          "#   real    - упала руда, блок настоящий\n"
          "#   fake    - упало другое (булыжник, сланец...), фейк анти-xray\n"
          "#   nodrop  - не упало ничего (далеко, призрак или полный "
          "инвентарь)\n"
          "#   skip    - не копали: первый блок этого кластера оказался "
          "фейком\n"
          "#   unknown - проверку прервали (выключил модуль, сменил мир)\n"
          "#   pattern - (только в итоге) не копали вовсе: та же фигура на том "
          "же месте в соседних чанках = фейк\n"
          "#   d=      - сколько блоков было от тебя до руды в момент удара; "
          "в итоге сессии - таблица по дистанции\n",
          mDebugSession)) {
    mDbgFileFailed = true;
    spdlog::error("[OreMinerV2][Debug] cannot open {}", path);
    return false;
  }
  debugNoteSettings();
  return true;
}

// Строка-комментарий с тем, от чего зависят вердикты: по дампу видно, при
// каких условиях копали. Пишется при открытии файла.
void OreMinerV2::debugNoteSettings() {
  if (!mDbgFile.is_open())
    return;
  mDbgFile << "# " << clockString() << " копаю до "
           << static_cast<int>(mineReach()) << " бл., Step Distance: "
           << std::fixed << std::setprecision(1) << mStepDistance.mValue
           << ", Follow: " << (mFollow.mValue ? "on" : "off")
           << ", Auto Relocate: ";
  if (mAutoRelocate.mValue)
    mDbgFile << "on (Idle Time " << mIdleTime.mValue << " с, "
             << hopCount() << " x " << static_cast<int>(kHopDistance)
             << ", пауза " << hopDelayMs() << " мс)";
  else
    mDbgFile << "off";
  mDbgFile << ", Auto Drop: " << (mAutoDrop.mValue ? "on" : "off")
           << ", Bot: " << (mBot.mValue ? "on" : "off");
  if (mBot.mValue)
    mDbgFile << " (creative cmd '" << mBotCreativeCmd.mValue
             << "', survival cmd '" << mBotSurvivalCmd.mValue << "')";
  mDbgFile << '\n';
  mDbgFile.flush();
}

bool OreMinerV2::debugOpenSeen() {
  if (mDbgSeenFile.is_open())
    return true;
  if (mDebugDir.empty() || mDbgSeenFailed)
    return false;

  const std::string path = mDebugDir + "OreMinerV2_seen.txt";
  if (!openAppendLog(
          mDbgSeenFile, path,
          "# OreMinerV2 Dump Seen: всё, что модуль увидел, БЕЗ проверки "
          "(фейки тоже)\n"
          "# x y z | руда | дистанция | экран x y (\"-\" - был за кадром)\n",
          mDebugSession)) {
    mDbgSeenFailed = true;
    spdlog::error("[OreMinerV2][Debug] cannot open {}", path);
    return false;
  }
  return true;
}

// Dump Seen: всё, что модуль увидел (без проверки, вместе с фейками).
void OreMinerV2::debugFlush(const std::vector<DebugRow> &rows) {
  if (rows.empty())
    return;
  if (!debugOpenSeen())
    return;

  for (const auto &r : rows) {
    mDbgSeenFile << r.pos.x << ' ' << r.pos.y << ' ' << r.pos.z << ' '
                 << oreTypeName(r.blockId) << ' ' << std::fixed
                 << std::setprecision(1) << r.distance;
    if (r.onScreen)
      mDbgSeenFile << ' ' << std::setprecision(0) << r.screenX << ' '
                   << r.screenY;
    else
      mDbgSeenFile << " -";
    mDbgSeenFile << '\n';
  }
  mDbgSeenFile.flush();

  mDebugRows += static_cast<int>(rows.size());
}

// Одна строка в OreMinerV2.txt:
//   "x y z руда вердикт d=дистанция что_упало время [пометка]".
// Первые три числа — координаты, так что файл можно и читать глазами, и
// разбирать скриптом/фильтровать по слову (real/fake). d=- — блок не копали
// (skip), дистанции нет.
void OreMinerV2::debugWriteRow(const BlockPos &pos, int oreId,
                               const char *verdict, float dist,
                               const std::string &got, const char *note) {
  if (!debugOpenFile())
    return;

  mDbgFile << pos.x << ' ' << pos.y << ' ' << pos.z << ' '
           << oreTypeName(oreId) << ' ' << verdict << " d=";
  if (dist >= 0.f)
    mDbgFile << std::fixed << std::setprecision(1) << dist;
  else
    mDbgFile << '-';
  mDbgFile << ' ' << (got.empty() ? std::string("-") : got) << ' '
           << clockString();
  if (note && *note)
    mDbgFile << ' ' << note;
  mDbgFile << '\n';
  mDbgFile.flush();
}

void OreMinerV2::debugWriteVerdict(const PendingCheck &pc, DropVerdict v) {
  switch (v) {
  case DropVerdict::Real:
    mDbgReal++;
    break;
  case DropVerdict::Fake:
    mDbgFake++;
    break;
  case DropVerdict::NoDrop:
    mDbgNoDrop++;
    break;
  default:
    mDbgUnknown++;
    break;
  }

  const char *note = (v == DropVerdict::NoDrop && pc.invFull)
                         ? "(инвентарь полон)"
                         : nullptr;
  // В статистику по дистанции — только честные вердикты. nodrop при полном
  // инвентаре — не из-за дистанции, unknown — проверку прервали.
  if (pc.dist >= 0.f && v != DropVerdict::Unknown &&
      !(v == DropVerdict::NoDrop && pc.invFull))
    mDbgDist.push_back({pc.dist, v});
  debugWriteRow(pc.pos, pc.oreId, verdictName(v), pc.dist,
                formatGains(pc.seen), note);
}

// Блок фейкового кластера, который так и не копали: первый блок кластера не
// дал нужного дропа, и весь кластер ушёл в чёрный список. Пишем, чтобы было
// видно, что модуль его видел и почему пропустил.
void OreMinerV2::debugWriteSkip(const BlockPos &pos,
                                const PendingCheck &first) {
  mDbgSkip++;
  debugWriteRow(pos, first.oreId, "skip", -1.f, "", nullptr);
}

// =============================================================
// DEBUG — дистанция: таблица и порог nodrop
// =============================================================
//
// Совет — простейший порог: перебираем все границы между отсортированными
// дистанциями и берём ту, где меньше всего «ошибок» = nodrop ближе порога +
// нормальных дропов (real/fake) дальше порога. Если ни одна граница не лучше,
// чем «порога нет», — значит nodrop от дистанции не зависит. При равенстве
// берём порог побольше: лишний nodrop дешевле потерянного алмаза.
OreMinerV2::DistAdvice
OreMinerV2::adviseMaxDistance(std::vector<DistSample> s) {
  DistAdvice a;
  std::sort(s.begin(), s.end(),
            [](const DistSample &x, const DistSample &y) { return x.d < y.d; });
  const int n = static_cast<int>(s.size());
  for (const auto &e : s) {
    if (e.v == DropVerdict::NoDrop)
      a.noDrops++;
    if (e.v == DropVerdict::Real)
      a.farthestReal = (std::max)(a.farthestReal, e.d);
  }
  if (n < 10 || a.noDrops < 3)
    return a; // мало данных для вывода

  // k — сколько первых (ближних) сэмплов «до порога». Без порога (k = n)
  // ошибки = все nodrop; порог берём, только если он строго лучше. Смотрим
  // только пороги, у которых с обеих сторон хватает данных (ближе — хотя бы
  // 3 блока, дальше — хотя бы 3 nodrop) и ближе порога nodrop меньше
  // половины: если и вблизи сплошь nodrop, дело не в дистанции.
  int bestK = -1, bestErr = INT_MAX;
  int nearNo = 0;
  for (int k = 0; k < n; k++) {
    if (k >= 3 && s[k - 1].d < s[k].d && a.noDrops - nearNo >= 3 &&
        nearNo * 2 < k) {
      const int farDrops = (n - k) - (a.noDrops - nearNo);
      const int err = nearNo + farDrops;
      if (err <= bestErr) { // <= : при равенстве — порог дальше
        bestErr = err;
        bestK = k;
      }
    }
    if (s[k].v == DropVerdict::NoDrop)
      nearNo++;
  }
  if (bestK < 0 || bestErr >= a.noDrops)
    return a; // порог не помогает (или даже ближние блоки — сплошь nodrop)

  a.nearAll = bestK;
  a.farAll = n - bestK;
  a.nearNo = 0;
  for (int i = 0; i < bestK; i++)
    a.nearNo += s[i].v == DropVerdict::NoDrop ? 1 : 0;
  a.farNo = a.noDrops - a.nearNo;
  // Целый порог между самым дальним «ближним» и самым ближним «дальним»:
  // середина, но так, чтобы ближние блоки под лимит всё-таки попадали.
  const float nearMax = s[bestK - 1].d, farMin = s[bestK].d;
  int limit = static_cast<int>(std::floor((nearMax + farMin) * 0.5f));
  if (static_cast<float>(limit) < nearMax && std::ceil(nearMax) < farMin)
    limit = static_cast<int>(std::ceil(nearMax));
  a.limit = limit;
  a.ok = a.limit > 0;
  return a;
}

// В конец сессии: real/fake/nodrop по корзинам в 10 блоков + совет.
void OreMinerV2::debugWriteDistanceSummary() {
  if (!mDbgFile.is_open() || mDbgDist.empty())
    return;

  constexpr int kBucket = 10;
  std::map<int, std::array<int, 3>> buckets; // начало корзины -> r/f/n
  for (const auto &e : mDbgDist) {
    auto &b = buckets[static_cast<int>(e.d) / kBucket * kBucket];
    b[e.v == DropVerdict::Real ? 0 : e.v == DropVerdict::Fake ? 1 : 2]++;
  }
  mDbgFile << "# дистанция до руды (блоков) -> real / fake / nodrop:\n";
  for (const auto &[from, c] : buckets) {
    char line[96];
    snprintf(line, sizeof(line), "#   %3d-%-3d  %3d / %3d / %3d\n", from,
             from + kBucket, c[0], c[1], c[2]);
    mDbgFile << line;
  }

  const DistAdvice a = adviseMaxDistance(mDbgDist);
  if (a.ok)
    mDbgFile << "# nodrop заметно чаще дальше " << a.limit << " бл. (ближе: "
             << a.nearNo << " nodrop из " << a.nearAll << ", дальше: "
             << a.farNo << " из " << a.farAll << "), копаю до "
             << static_cast<int>(mineReach()) << "\n";
  else if (a.noDrops < 3 || mDbgDist.size() < 10)
    mDbgFile << "# порог nodrop: пока мало данных (nodrop: " << a.noDrops
             << ")\n";
  else
    mDbgFile << "# nodrop от дистанции не зависит\n";
  if (a.farthestReal >= 0.f)
    mDbgFile << "# самый дальний real: " << std::fixed << std::setprecision(1)
             << a.farthestReal << '\n';
}

void OreMinerV2::onEnable() {
  gFeatureManager->mDispatcher
      ->listen<BaseTickEvent, &OreMinerV2::onBaseTickEvent>(this);
  gFeatureManager->mDispatcher
      ->listen<PacketOutEvent, &OreMinerV2::onPacketOutEvent,
               nes::event_priority::ABSOLUTE_LAST>(this);
  gFeatureManager->mDispatcher
      ->listen<PacketInEvent, &OreMinerV2::onPacketInEvent>(this);
  gFeatureManager->mDispatcher->listen<RenderEvent, &OreMinerV2::onRenderEvent>(
      this);
  gFeatureManager->mDispatcher
      ->listen<BlockChangedEvent, &OreMinerV2::onBlockChangedEvent>(this);

  mState = MineState::Idle;
  mCurrentCluster.clear();
  mCurrentClusterIdx = 0;
  mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
  mPending = PendingCheck{};
  botResetTarget();
  mBotPhase = BotPhase::None;
  mTickDelay = 0;
  mBlocksMined = 0;
  mFakeClusters = 0;
  mClusterNo = 0;
  mClusterReal = mClusterFake = mClusterNoDrop = 0;
  mMinedPositions.clear();
  mPatternSkipped.clear();
  mNoDropStreak = mStreakLevel = 0;
  mNodropGrace = 0;
  mPauseUntil = 0;
  mSinceLastDrop.clear();
  mRetriedOnce.clear();
  cancelRelocation();
  mHopTurn = 0;
  mEmptyRelocations = 0;
  mRelocations = 0;
  mDropsSinceHop = 0;
  mOutOfReach = 0;
  mLastBusyAt = static_cast<uint64_t>(NOW);
  // Auto Drop: что считать мусором, узнаём заново.
  mJunkNames.clear();
  mInvPrev.clear();
  mInvPrevValid = false;
  mDropAskedAt.fill(0);
  mJustDropped.clear();
  mLastMinedAt = 0;
  mDropSettle = false;
  mJunkDropped = 0;
  OreMinerV2Impl::hiddenReset(static_cast<uint64_t>(NOW));

  {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    mPacketPositions.clear();
    syncSpotsWorld(); // тот же мир — память шаблонов с прошлого включения цела
    resetScan();
  }

  auto player = ClientInstance::get()->getLocalPlayer();
  if (player) {
    auto rot = player->getActorRotationComponent();
    if (rot)
      mRots = {rot->mPitch, rot->mYaw, rot->mYaw};
  }

  if (mBot.mValue) {
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §bBot ON§7: нужен креатив (gm в чат: '{}'). Найденную "
        "руду ломаю по-человечески в выживании, обратно — '{}'",
        mBotCreativeCmd.mValue, mBotCreativeCmd.mValue));
  }
}

void OreMinerV2::onDisable() {
  gFeatureManager->mDispatcher
      ->deafen<BaseTickEvent, &OreMinerV2::onBaseTickEvent>(this);
  gFeatureManager->mDispatcher
      ->deafen<PacketOutEvent, &OreMinerV2::onPacketOutEvent>(this);
  gFeatureManager->mDispatcher
      ->deafen<PacketInEvent, &OreMinerV2::onPacketInEvent>(this);
  gFeatureManager->mDispatcher->deafen<RenderEvent, &OreMinerV2::onRenderEvent>(
      this);
  gFeatureManager->mDispatcher
      ->deafen<BlockChangedEvent, &OreMinerV2::onBlockChangedEvent>(this);

  std::lock_guard<std::recursive_mutex> lk(mMutex);

  // Bot на середине цикла (выживание/ломание): останавливаем ломание честно
  // и возвращаем режим в креатив командой в чат, чтобы игрок не остался в
  // выживании посреди ямки.
  if (mBotPhase == BotPhase::HumanMining ||
      mBotPhase == BotPhase::EnsureSurvival) {
    auto player = ClientInstance::get()->getLocalPlayer();
    if (player) {
      botStopHuman(player);
      const std::string cmd = mBotCreativeCmd.mValue.empty()
                                  ? std::string("gm")
                                  : mBotCreativeCmd.mValue;
      PacketUtils::sendChatMessage(cmd);
    }
  }
  botResetTarget();
  mBotPhase = BotPhase::None;

  // Блок, который сломали прямо перед выключением, ещё ждёт дроп — пишем его
  // с тем, что успело прийти (или unknown), пока файлы открыты.
  abortCheck();

  mState = MineState::Idle;
  mCurrentCluster.clear();
  mCurrentClusterIdx = 0;
  mMinedPositions.clear();
  mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
  mPacketPositions.clear();
  mFoundBlocks.clear();
  mFilteredBlocks.clear();
  mBlacklistedPositions.clear();
  mPatternBlocks.clear();
  mNoDropStreak = mStreakLevel = 0;
  mNodropGrace = 0;
  mPauseUntil = 0;
  mSinceLastDrop.clear();
  mRetriedOnce.clear();
  cancelRelocation();
  OreMinerV2Impl::hiddenReset(static_cast<uint64_t>(NOW)); // восстановление после скачка — стоп

  // Файлы дампа закрываем, как только модуль выключили: каждая строка уже
  // сброшена на диск в момент записи, здесь только итог в чат.
  if (mDebugWasOn)
    debugStop();
  mDebugWasOn = false;
}

// =============================================================
// BLOCK CHANGED — incremental update
// =============================================================

void OreMinerV2::onBlockChangedEvent(BlockChangedEvent &event) {
  if (!ClientInstance::get()->getLevelRenderer())
    return;

  std::lock_guard<std::recursive_mutex> lk(mMutex);

  auto player = ClientInstance::get()->getLocalPlayer();
  if (!player)
    return;

  float dist = glm::distance(glm::vec3(event.mBlockPos) + glm::vec3(0.5f),
                             *player->getPos());
  if (dist > scanReach())
    return;

  if (mBlacklistedPositions.contains(event.mBlockPos))
    return;

  int newId = event.mNewBlock->mLegacy->getBlockId();

  if (isEnabledOre(newId)) {
    noteSubOre(event.mBlockPos);
    rememberOre(event.mBlockPos, true);
    mFoundBlocks[event.mBlockPos] = {
        event.mNewBlock, AABB(event.mBlockPos, glm::vec3(1.f, 1.f, 1.f)),
        getOreColor(newId)};
    mScanDirty = true;
  } else {
    removeBlockIncremental(event.mBlockPos);
  }
}

// =============================================================
// MOVE PACKET HELPER
// =============================================================

std::shared_ptr<MovePlayerPacket>
OreMinerV2::createPacketForPos(glm::vec3 pos) {
  auto player = ClientInstance::get()->getLocalPlayer();
  auto pkt = MinecraftPackets::createPacket<MovePlayerPacket>();
  pkt->mPos = pos;
  pkt->mPlayerID = player->getRuntimeID();
  pkt->mRot = {mRots.x, mRots.y};
  pkt->mYHeadRot = mRots.z;
  pkt->mResetPosition = PositionMode::Teleport;
  pkt->mOnGround = true;
  pkt->mRidingID = -1;
  pkt->mCause = TeleportationCause::Unknown;
  pkt->mSourceEntityType = ActorType::Player;
  pkt->mTick = 0;
  return pkt;
}

// =============================================================
// CHAIN TP
// =============================================================

void OreMinerV2::straightLineTP(glm::vec3 from, glm::vec3 to,
                                bool saveForRender) {
  auto sender = ClientInstance::get()->getPacketSender();
  if (!sender)
    return;

  float step = mStepDistance.mValue;
  glm::vec3 diff = to - from;
  float total = glm::length(diff);

  if (total < 0.01f) {
    sender->sendToServer(createPacketForPos(to).get());
    return;
  }

  glm::vec3 dir = glm::normalize(diff);
  glm::vec3 cur = from;
  std::vector<glm::vec3> positions;

  while (glm::distance(cur, to) > step) {
    cur += dir * step;
    positions.push_back(cur);
    sender->sendToServer(createPacketForPos(cur).get());
  }
  positions.push_back(to);
  sender->sendToServer(createPacketForPos(to).get());

  if (saveForRender) {
    mPacketPositions = positions;
    mLastPathTime = NOW;
  }
}

// =============================================================
// INVENTORY SNAPSHOT
// =============================================================

OreMinerV2::InvSnapshot OreMinerV2::getInventorySnapshot(int *usedSlots) {
  InvSnapshot snap;
  if (usedSlots)
    *usedSlots = 0;
  auto player = ClientInstance::get()->getLocalPlayer();
  if (!player)
    return snap;
  auto supplies = player->getSupplies();
  if (!supplies)
    return snap;
  auto container = supplies->getContainer();
  if (!container)
    return snap;

  for (int i = 0; i < 36; i++) {
    auto item = container->getItem(i);
    if (!item || !item->mItem || !item->getItem() || item->mCount <= 0)
      continue;
    snap[item->getItem()->mName] += item->mCount;
    if (usedSlots)
      (*usedSlots)++;
  }
  return snap;
}

// =============================================================
// DROP VERIFICATION — по дропу в инвентаре (на сервере автоподбор)
// =============================================================
//
//  1. Прямо перед ударом снимаем инвентарь (startCheck).
//  2. Каждый тик сравниваем текущий инвентарь с этим снимком (pollCheck):
//     прибавилось то, что падает с этой руды            -> real;
//     прибавилось что-то другое (булыжник, сланец, ...)  -> fake — но перед
//       вердиктом ждём ещё тик: вдруг нужный предмет идёт следующим пакетом;
//     за Verify Timeout не прибавилось ничего            -> nodrop.
//     Дроп пришёл раньше таймаута — вердикт сразу, ждать до конца не нужно.
//  3. Пока вердикта нет, следующий блок не ломаем: только так каждый дроп
//     честно привязан к своей координате.
//
// Первый блок кластера проверяется всегда (как и раньше): не real — весь
// кластер в чёрный список. Последний — тоже всегда: пока его дроп не пришёл,
// следующий кластер не начинаем (иначе хвост дропа прошлого кластера попадёт
// в проверку нового). С Debug проверяется каждый блок, и всё пишется в дамп.

std::string OreMinerV2::toLowerAscii(std::string s) {
  for (char &c : s)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  return s;
}

OreMinerV2::DropList OreMinerV2::inventoryGains(const InvSnapshot &before,
                                                const InvSnapshot &after) {
  DropList gains;
  for (const auto &[name, cnt] : after) {
    auto it = before.find(name);
    const int prev = it == before.end() ? 0 : it->second;
    if (cnt > prev)
      gains.emplace_back(name, cnt - prev);
  }
  std::sort(gains.begin(), gains.end());
  return gains;
}

// Копим максимум прироста за всё ожидание: если другой модуль (InvManager и
// т.п.) успел выкинуть булыжник из инвентаря, мы всё равно помним, что он упал.
void OreMinerV2::mergeGains(DropList &acc, const DropList &now) {
  for (const auto &[name, cnt] : now) {
    auto it = std::find_if(acc.begin(), acc.end(),
                           [&](const auto &e) { return e.first == name; });
    if (it == acc.end())
      acc.emplace_back(name, cnt);
    else
      it->second = (std::max)(it->second, cnt);
  }
  std::sort(acc.begin(), acc.end());
}

bool OreMinerV2::hasGainOf(const DropList &gains, const char *what) {
  if (!what || !*what)
    return false;
  for (const auto &[name, cnt] : gains)
    if (cnt > 0 && toLowerAscii(name).find(what) != std::string::npos)
      return true;
  return false;
}

OreMinerV2::DropVerdict OreMinerV2::judgeDrop(const DropList &gains,
                                              int oreId) {
  if (hasGainOf(gains, expectedDropName(oreId)))
    return DropVerdict::Real;
  if (!gains.empty())
    return DropVerdict::Fake;
  return DropVerdict::NoDrop;
}

std::string OreMinerV2::formatGains(const DropList &gains) {
  std::string s;
  for (const auto &[name, cnt] : gains) {
    if (!s.empty())
      s += '|';
    s += name;
    s += ':';
    s += std::to_string(cnt);
  }
  return s;
}

void OreMinerV2::startCheck(const BlockPos &pos, int seenId, bool decides,
                            InvSnapshot before) {
  mPending = PendingCheck{};
  mPending.active = true;
  mPending.decides = decides;
  mPending.pos = pos;
  // Что должно выпасть — по типу кластера; если его почему-то нет, то по
  // блоку, который стоял в мире в момент удара.
  mPending.oreId = getOreType(mCurrentClusterOreId) != OreType::None
                       ? mCurrentClusterOreId
                       : seenId;
  mPending.clusterNo = mClusterNo;
  mPending.clusterSize = static_cast<int>(mCurrentCluster.size());
  mPending.minedAt = NOW;
  mPending.dist = mLastMineDist; // мерили до телепорта (Follow двигает игрока)
  mPending.before = std::move(before);
  // Auto Drop выкинул стаки в этом же ударе — учитывается в pollCheck.
  mPending.dropped = std::move(mJustDropped);
  mJustDropped.clear();
}

bool OreMinerV2::pollCheck() {
  if (!mPending.active)
    return true;

  int used = 0;
  const InvSnapshot after = getInventorySnapshot(&used);
  if (mPending.dropped.empty()) {
    mergeGains(mPending.seen, inventoryGains(mPending.before, after));
  } else {
    // Auto Drop выкинул стаки в этом же ударе. Пока сервер этого не
    // подтвердил, стаки ещё в инвентаре; потом их станет меньше на столько
    // же. Стало меньше, чем было до удара, — выброс применён, считаем от
    // «было минус выкинуто», иначе — от «было». Так дроп с этого блока
    // (булыжник у фейка) не теряется на фоне выкинутого и не появляется
    // ложный прирост, пока сервер ещё не ответил.
    InvSnapshot base = mPending.before;
    for (const auto &[name, cnt] : mPending.dropped) {
      auto a = after.find(name);
      const int have = a == after.end() ? 0 : a->second;
      int &b = base[name];
      if (have < b) {
        b = (std::max)(0, b - cnt);
        mPending.dropApplied = true;
      }
    }
    mergeGains(mPending.seen, inventoryGains(base, after));
  }
  mPending.invFull = used >= 36;

  const uint64_t now = NOW;
  const bool gotExpected =
      hasGainOf(mPending.seen, expectedDropName(mPending.oreId));

  if (!mPending.seen.empty() && mPending.firstGainAt == 0) {
    mPending.firstGainAt = now;
    if (!gotExpected)
      return false; // пришло «не то» — ещё тик, вдруг нужное идёт следом
  }

  const bool timedOut =
      now - mPending.minedAt >= static_cast<uint64_t>(mVerifyTimeout.mValue);
  if (mPending.seen.empty() && !timedOut)
    return false; // дроп ещё в пути

  DropVerdict v = judgeDrop(mPending.seen, mPending.oreId);
  // Сервер ломает и выкидывает по порядку: дроп с блока (булыжник у фейка)
  // мог лечь в тот же стак и уйти вместе с ним. Тогда «ничего не пришло» —
  // не nodrop, а неизвестно (в серию «без дропа» не идёт).
  if (v == DropVerdict::NoDrop && mPending.dropApplied)
    v = DropVerdict::Unknown;
  finishCheck(v, now);
  return true;
}

// Общая часть finishCheck/abortCheck: счётчики кластера, лог, строка в дамп.
void OreMinerV2::recordCheck(const PendingCheck &pc, DropVerdict v,
                             uint64_t now) {
  if (pc.clusterNo == mClusterNo) {
    if (v == DropVerdict::Real)
      mClusterReal++;
    else if (v == DropVerdict::Fake)
      mClusterFake++;
    else if (v == DropVerdict::NoDrop)
      mClusterNoDrop++;
  }

  const uint64_t gotAt = pc.firstGainAt ? pc.firstGainAt : now;
  const uint64_t waitMs = gotAt > pc.minedAt ? gotAt - pc.minedAt : 0;
  if (v == DropVerdict::Real)
    spdlog::info("[OreMinerV2] real {} ({}, {}, {}) at {:.1f} blocks got '{}' "
                 "in {} ms",
                 oreTypeName(pc.oreId), pc.pos.x, pc.pos.y, pc.pos.z, pc.dist,
                 formatGains(pc.seen), waitMs);
  else
    spdlog::warn("[OreMinerV2] {} {} ({}, {}, {}) at {:.1f} blocks got '{}' "
                 "in {} ms{}",
                 verdictName(v), oreTypeName(pc.oreId), pc.pos.x, pc.pos.y,
                 pc.pos.z, pc.dist, formatGains(pc.seen), waitMs,
                 pc.invFull ? " [inventory full]" : "");

  if (mDebug.mValue)
    debugWriteVerdict(pc, v);
}

void OreMinerV2::finishCheck(DropVerdict v, uint64_t now) {
  const PendingCheck pc = std::move(mPending);
  mPending = PendingCheck{};

  // «Без дропа» на первом блоке жилы — это почти всегда опоздавший дроп (по
  // дампу 43 nodrop из 482 блоков, и по тем же координатам после перепроверки
  // приходит real). Раньше первый же nodrop отправлял в чёрный список ВСЮ
  // жилу — вместе с настоящей рудой, и она ждала паузы. Теперь жила остаётся:
  // просто идём к следующей, а эти блоки сканер найдёт снова. Поблажка одна
  // на «дропы идут»: как только дроп перестал идти совсем (второй nodrop
  // подряд), жила, как и раньше, в чёрный список.
  if (v == DropVerdict::Real || v == DropVerdict::Fake)
    mNodropGrace = 0; // что-то упало — дропы идут, поблажка снова доступна
  if (v == DropVerdict::NoDrop && pc.decides && !pc.invFull &&
      mNodropGrace == 0) {
    mLastBusyAt = now;
    ++mNodropGrace;
    recordCheck(pc, v, now); // в дамп и счётчики — как обычно
    mCurrentCluster.clear();
    mCurrentClusterIdx = 0;
    mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
    mState = MineState::Idle;
    mTickDelay = 2;
    return;
  }

  mLastBusyAt = now;
  if (v == DropVerdict::Real || v == DropVerdict::Fake)
    mDropsSinceHop++; // что-то упало — переезд был не впустую
  recordCheck(pc, v, now);

  // Полный инвентарь: автоподбору некуда положить дроп, и любой кластер
  // будет выглядеть «пустым». Предупреждаем не чаще раза в 10 секунд.
  if (v == DropVerdict::NoDrop && pc.invFull &&
      now - mLastInvFullWarn > 10000) {
    mLastInvFullWarn = now;
    ChatUtils::displayClientMessage(
        "§7[OreMinerV2] §cИнвентарь полон§7 — дропу некуда упасть, руду "
        "проверить нельзя");
  }

  if (pc.decides && v != DropVerdict::Real)
    rejectCluster(pc, v);
  trackNoDropStreak(v, pc.invFull, now);
}

// Первый блок кластера не дал нужного дропа — кластер фейковый: в чёрный
// список целиком (как и раньше), остальные блоки не трогаем.
void OreMinerV2::rejectCluster(const PendingCheck &pc, DropVerdict v) {
  mFakeClusters++;
  spdlog::warn("[OreMinerV2] FAKE cluster ({} blocks)! Blacklisting.",
               mCurrentCluster.size());

  if (mDebug.mValue) {
    for (size_t i = 1; i < mCurrentCluster.size(); i++)
      debugWriteSkip(mCurrentCluster[i], pc);

    const std::string got = formatGains(pc.seen);
    ChatUtils::displayClientMessage(fmt::format(
        "§7[OreMinerV2] §fКластер §e#{}§f {} ({} бл., d={:.0f}): §c{}§7 ({}) — "
        "пропущен",
        pc.clusterNo, oreTypeName(pc.oreId), pc.clusterSize, pc.dist,
        v == DropVerdict::Fake ? "FAKE" : "NO DROP",
        got.empty() ? std::string("ничего") : got));
  }

  blacklistPositions(mCurrentCluster);
  for (auto &p : mCurrentCluster)
    mMinedPositions.insert(p);
  // Выкинут за «без дропа»: если окажется, что это сервер перестал ломать
  // блоки, trackNoDropStreak вернёт кластер на перепроверку.
  if (v == DropVerdict::NoDrop)
    mSinceLastDrop.insert(mSinceLastDrop.end(), mCurrentCluster.begin(),
                          mCurrentCluster.end());

  mCurrentCluster.clear();
  mCurrentClusterIdx = 0;
  mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
  mState = MineState::Idle;
  mTickDelay = 2;
}

// Столько переездов подряд — и ни одного дропа: дело не в месте (не те руды
// включены, стоишь слишком высоко, регион, где ломать нельзя...). Дальше не
// прыгаем, чтобы не улететь неизвестно куда: Auto Relocate выключается.
// true — выключили, переезжать нельзя.
static bool stopIfEmptyRelocations(OreMinerV2 &m) {
  if (m.mRelocations == 0 || m.mDropsSinceHop > 0 ||
      m.mEmptyRelocations + 1 < OreMinerV2::kMaxEmptyRelocations)
    return false;
  m.mAutoRelocate.mValue = false;
  m.mEmptyRelocations = 0;
  std::string hint = "Проверь, какие руды включены";
  if (auto player = ClientInstance::get()->getLocalPlayer()) {
    const float y = player->getPos()->y;
    if (y > 40.f)
      hint = fmt::format("Ты на y={:.0f}, а алмазы ниже y=16 — спустись "
                         "(.tp ~ 10 ~)",
                         y);
  }
  spdlog::warn("[OreMinerV2] Auto Relocate stopped: {} relocations in a row "
               "without any drop",
               OreMinerV2::kMaxEmptyRelocations);
  ChatUtils::displayClientMessage(fmt::format(
      "§7[OreMinerV2] §cAuto Relocate выключен§7: {} переездов подряд — и ни "
      "одного дропа. {}",
      OreMinerV2::kMaxEmptyRelocations, hint));
  return true;
}

// =============================================================
// AUTO DROP — мусор после копки
// =============================================================
//
// Мусор — всё, что прибавилось в инвентаре, пока модуль копает (ломает блок
// или прошло меньше 2 с с последнего), кроме нужного: алмазов (и угля /
// изумрудов, если их копаем) и на всякий случай инструментов, брони, еды.
// Выкидывается целыми стаками прямо в mineBlockAtPos, между ударом и
// телепортом обратно: сервер в этот момент видит нас у руды, и вещи падают
// там (до 60 блоков от нас), автоподбор не возвращает их обратно.

bool OreMinerV2::isKeptItem(const std::string &n) const {
  if (n.find("diamond") != std::string::npos)
    return true; // алмазы, алмазная руда (шёлк), алмазные инструменты
  if (mCoal.mValue && n.find("coal") != std::string::npos)
    return true;
  if (mIron.mValue && n.find("iron") != std::string::npos)
    return true;
  if (mGold.mValue && n.find("gold") != std::string::npos)
    return true;
  if (mEmerald.mValue && n.find("emerald") != std::string::npos)
    return true;
  static const char *const kKeep[] = {
      "pickaxe", "sword",  "_axe",    "shovel", "_hoe",   "helmet",
      "chestplate", "leggings", "boots", "totem", "elytra", "shield",
      "bow",     "apple",  "bread",   "beef",   "porkchop", "steak",
      "carrot",  "potato", "golden",  "pearl",  "shulker", "netherite"};
  for (const char *k : kKeep)
    if (n.find(k) != std::string::npos)
      return true;
  return false;
}

void OreMinerV2::learnJunk(uint64_t now) {
  if (!mAutoDrop.mValue) {
    mJunkNames.clear();
    mInvPrevValid = false;
    return;
  }
  InvSnapshot cur = getInventorySnapshot();
  const bool fromMining = mPending.active || mState == MineState::Mining ||
                          (mLastMinedAt != 0 && OreMinerV2Impl::since(now, mLastMinedAt) < 2000);
  if (mInvPrevValid && fromMining) {
    for (const auto &[name, cnt] : cur) {
      auto it = mInvPrev.find(name);
      const int was = it == mInvPrev.end() ? 0 : it->second;
      if (cnt > was && !isKeptItem(toLowerAscii(name)) &&
          mJunkNames.insert(name).second)
        spdlog::info("[OreMinerV2] Auto Drop: '{}' -> junk", name);
    }
  }
  mInvPrev = std::move(cur);
  mInvPrevValid = true;
}

void OreMinerV2::dropJunkHere(Inventory *container) {
  mJustDropped.clear();
  if (!mAutoDrop.mValue || mJunkNames.empty() || !container)
    return;
  const uint64_t now = NOW;
  int n = 0;
  for (int i = 0; i < 36 && n < kDropStacksPerBlock; i++) {
    auto item = container->getItem(i);
    if (!item || !item->mItem || !item->getItem() || item->mCount <= 0)
      continue;
    const std::string &name = item->getItem()->mName;
    if (!mJunkNames.contains(name) || isKeptItem(toLowerAscii(name)))
      continue;
    if (mDropAskedAt[i] != 0 && OreMinerV2Impl::since(now, mDropAskedAt[i]) < 1500)
      continue; // уже выкидывали — ждём, пока сервер ответит
    mJustDropped[name] += item->mCount; // до dropSlot: стак ещё на месте
    container->dropSlot(i);
    mDropAskedAt[i] = now;
    n++;
  }
  mJunkDropped += n;
  if (n > 0)
    mDropSettle = true;
}

// Сервер иногда перестаёт ломать блоки (откат античита, сломалась кирка, лаг):
// тогда «без дропа» идёт с ЛЮБОГО блока — даже с фейка, который обычно даёт
// булыжник. В логе так было дважды (9 и 24 проверки подряд), и два настоящих
// алмаза из такой полосы ушли в чёрный список — в следующей сессии те же
// координаты дали real. Поэтому kNoDropStreak «без дропа» подряд -> пауза
// (2, 4, 8, 16 с), а всё, что сломано/выкинуто с последнего нормального дропа,
// возвращается на перепроверку. Каждый блок — максимум один раз, чтобы честные
// пустышки (фейк поверх воздуха/бедрока) не крутились по кругу.
void OreMinerV2::trackNoDropStreak(DropVerdict v, bool invFull, uint64_t now) {
  if (v == DropVerdict::Real || v == DropVerdict::Fake) {
    // Дроп идёт — сервер блоки ломает; одиночный nodrop до этого был честным.
    mNoDropStreak = 0;
    mStreakLevel = 0;
    mSinceLastDrop.clear();
    return;
  }
  if (v != DropVerdict::NoDrop)
    return;
  if (++mNoDropStreak % kNoDropStreak != 0)
    return;

  // Auto Relocate: в инвентарь ничего не падает — не ждём и не ставим на
  // паузу, а сразу переезжаем (переезд — в этом же тике, см. mRelocateNow).
  // Полный инвентарь переездом не лечится — тогда, как и раньше, пауза.
  if (mAutoRelocate.mValue && !invFull && !stopIfEmptyRelocations(*this)) {
    spdlog::warn("[OreMinerV2] {} checks in a row without any drop -> "
                 "relocating",
                 mNoDropStreak);
    mRelocateNow = fmt::format("{} блока подряд без дропа", mNoDropStreak);
    return;
  }

  auto source = ClientInstance::get()->getBlockSource();
  const std::vector<int> enabled = getEnabledBlockIds();
  int returned = 0;
  for (const BlockPos &p : mSinceLastDrop) {
    if (!mRetriedOnce.insert(p).second)
      continue;
    mBlacklistedPositions.erase(p);
    mMinedPositions.erase(p);
    returned++;
    // Не сломанный сервером блок возвращается клиенту — подхватываем сразу,
    // не дожидаясь, пока сканер снова дойдёт до этого чанка.
    Block *b = source ? source->getBlock(p) : nullptr;
    if (b && b->mLegacy &&
        std::ranges::find(enabled, b->mLegacy->getBlockId()) != enabled.end())
      mFoundBlocks[p] = {b, AABB(p, glm::vec3(1.f, 1.f, 1.f)),
                         getOreColor(b->mLegacy->getBlockId())};
  }
  mSinceLastDrop.clear();
  mScanDirty = true;

  // Недокопанный кластер бросаем: его остаток не помечен как сломанный и
  // вернётся вместе с остальными после паузы.
  mCurrentCluster.clear();
  mCurrentClusterIdx = 0;
  mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
  mState = MineState::Idle;

  const int pauseMs = 2000 << std::min(mStreakLevel, 3); // 2, 4, 8, 16 с
  mStreakLevel++;
  mPauseUntil = now + static_cast<uint64_t>(pauseMs);

  const char *why = invFull ? "инвентарь полон, освободи место"
                            : "похоже, сервер не ломает блоки (откат "
                              "античита? сломалась кирка? лаг?)";
  spdlog::warn("[OreMinerV2] {} checks in a row without any drop{} -> pause {} "
               "ms, {} blocks back for re-check",
               mNoDropStreak, invFull ? " (inventory full)" : "", pauseMs,
               returned);
  ChatUtils::displayClientMessage(fmt::format(
      "§7[OreMinerV2] §cПодряд без дропа: {}§7 — {}. Пауза {} с, на "
      "перепроверку: {} бл.",
      mNoDropStreak, why, pauseMs / 1000, returned));
  if (mDebug.mValue && mDbgFile.is_open()) {
    mDbgFile << "# " << clockString() << " подряд без дропа: " << mNoDropStreak
             << " - " << (invFull ? "инвентарь полон" : "сервер не ломает блоки")
             << ", пауза " << pauseMs / 1000 << " с, на перепроверку: "
             << returned << " бл.\n";
    mDbgFile.flush();
  }
}

void OreMinerV2::abortCheck() {
  if (!mPending.active)
    return;
  const PendingCheck pc = std::move(mPending);
  mPending = PendingCheck{};
  // Что успело прийти — по тому и судим. Не пришло ничего — честно unknown:
  // таймаут не истёк, утверждать nodrop нельзя.
  const DropVerdict v =
      pc.seen.empty() ? DropVerdict::Unknown : judgeDrop(pc.seen, pc.oreId);
  recordCheck(pc, v, NOW);
}

// =============================================================
// BOT — «gm в чат» цикл с честным ломанием (см. настройку Bot в .hpp)
// =============================================================
//
// Зачем: на сервере стоят жёсткие флаги на быстрое ломание. Обычный путь
// модуля (mineBlockAtPos) шлёт StartDestroy+StopDestroy+DestroyTransaction
// в ОДНОМ тике — для античита это телепорт под каждый блок и мгновенное
// ломание. Bot ломает цель как обычный игрок, а руду ищет/откапывает в
// креативе:
//
//   креатив: скан по всей дальности -> нашёл руду -> НЕ ломая её (в креативе
//   дропа не будет), выкапывает соседние блоки под ямку 2 высотой с твёрдым
//   полом и телепортируется в неё (ноги ровно на полу, скорость 0 — после
//   смены режима игрок не застревает и не получает урона от падения)
//   -> пишет в чат Survival Cmd ("gm") -> ждёт подтверждения режима и земли
//   под ногами -> ставит лучший инструмент, StartDestroy и ждёт РЕАЛЬНОЕ
//   число тиков по скорости ломания именно этого блока этим инструментом
//   (+2 тика запаса), всё время держа голову на блоке и взмахивая рукой
//   -> только теперь разрушение (GameMode, как у обычного игрока)
//   -> проверка дропа (общая pollCheck) -> Creative Cmd ("gm") в чат ->
//   креатив подтверждён — следующая руда.
//
// Команды уходят обычным сообщением чата (PacketUtils::sendChatMessage) —
// так же, как печатает игрок. По умолчанию обе "gm": расчёт на серверную
// команду-тоггл. Смена режима подтверждается по ActorGameTypeComponent;
// не подтвердилась за kBotGmTimeoutMs — повторная отправка (до kBotGmMaxTries),
// дальше цель пропускается, а не крутится вечно.

int OreMinerV2::botGameType(Actor *player) const {
  if (!player)
    return -1;
  int gt = -1;
  // getGameType() в SDK разыменовывает компонент без проверки — на всякий
  // случай ловим исключением.
  TRY_CALL([&]() { gt = player->getGameType(); });
  return gt;
}

bool OreMinerV2::botWaitGameType(int target, uint64_t now) {
  if (!mBotGmSent || now - mBotGmSentAt >= kBotGmTimeoutMs) {
    if (mBotGmSent && mBotGmRetries >= kBotGmMaxTries)
      return false;
    std::string cmd = target == 1 ? mBotCreativeCmd.mValue
                                  : mBotSurvivalCmd.mValue;
    if (cmd.empty())
      cmd = "gm";
    PacketUtils::sendChatMessage(cmd);
    mBotGmSent = true;
    ++mBotGmRetries;
    mBotGmSentAt = now;
    spdlog::info("[OreMinerV2][Bot] в чат '{}' (попытка {}/{}) -> {}", cmd,
                 mBotGmRetries, kBotGmMaxTries,
                 target == 1 ? "creative" : "survival");
  }
  return true;
}

void OreMinerV2::botResetTarget() {
  mBotTarget = {INT_MAX, INT_MAX, INT_MAX};
  mBotTargetIdx = -1;
  mBotSeenId = 0;
  mBotDecides = false;
  mBotBefore.clear();
  mBotPrevSlot = -1;
  mBotToolSlot = -1;
  mBotMineTicks = 0;
  mBotRequiredTicks = 0;
  mBotSwingTick = 0;
  mBotShouldRotate = false;
  mBotMineAttempts = 0;
  mBotPocketTries = 0;
  mBotSawAir = false;
  mBotSawAirAt = 0;
  mBotRetryAt = 0;
  mBotAirborneTicks = 0;
  mBotGmSent = false;
  mBotGmRetries = 0;
  mBotGmSentAt = 0;
  mBotPhaseAt = 0;
}

const char *OreMinerV2::botPhaseLabel() const {
  switch (mBotPhase) {
  case BotPhase::EnsureCreative:
    return "Bot: -> creative (gm)";
  case BotPhase::PickPocket:
    return "Bot: digging pocket";
  case BotPhase::EnsureSurvival:
    return "Bot: -> survival (gm)";
  case BotPhase::HumanMining:
    return "Bot: mining like a human";
  case BotPhase::RetryWait:
    return "Bot: server rollback — retrying";
  case BotPhase::DecideNext:
    return "Bot: next ore in pocket";
  case BotPhase::EnsureCreativeAfter:
    return "Bot: -> creative (gm)";
  default:
    return "Bot";
  }
}

bool OreMinerV2::botBeginTarget(const BlockPos &pos, int seenId, bool decides,
                                Actor *player, InvSnapshot before) {
  auto *src = ClientInstance::get()->getBlockSource();
  if (!src)
    return false;
  Block *b = nullptr;
  bool ok = TRY_CALL([&]() { b = src->getBlock(pos); });
  if (!ok || !b || !b->mLegacy || b->mLegacy->isAir())
    return false;

  mBotTarget = pos;
  mBotSeenId = seenId != 0 ? seenId : b->mLegacy->getBlockId();
  mBotDecides = decides;
  mBotBefore = std::move(before);
  mBotTargetIdx =
      (mCurrentClusterIdx >= 0 &&
       mCurrentClusterIdx < static_cast<int>(mCurrentCluster.size()) &&
       mCurrentCluster[mCurrentClusterIdx] == pos)
          ? mCurrentClusterIdx
          : -1;
  mBotPrevSlot = -1;
  mBotToolSlot = -1;
  mBotMineTicks = 0;
  mBotRequiredTicks = 0;
  mBotSwingTick = 0;
  mBotShouldRotate = false;
  mBotMineAttempts = 0;
  mBotPocketTries = 0;
  mBotSawAir = false;
  mBotSawAirAt = 0;
  mBotRetryAt = 0;
  mBotAirborneTicks = 0;
  mBotGmSent = false;
  mBotGmRetries = 0;
  mBotGmSentAt = 0;
  mBotPhaseAt = 0;
  mBotPhaseStart = static_cast<uint64_t>(NOW);
  mBotPhase = BotPhase::EnsureCreative;

  if (player && player->getPos())
    mLastMineDist =
        glm::distance(*player->getPos(), glm::vec3(pos) + glm::vec3(0.5f));
  return true;
}

void OreMinerV2::botStopHuman(Actor *player) {
  mBotShouldRotate = false;
  if (!player)
    return;
  if (mBotTarget.x != INT_MAX)
    botSendStopDestroy(player);
  if (mBotPrevSlot >= 0 && mBotPrevSlot < 36) {
    TRY_CALL([&]() {
      if (auto *s = player->getSupplies())
        s->mSelectedSlot = mBotPrevSlot;
    });
  }
}

// Цель не довели до копки (режим не сменился, откатило, нет ямки...):
// пропускаем её и уходим в креатив. Первый блок кластера при этом теряет
// «проверку дропом» — кластер продолжит со следующего блока, зато модуль
// не застревает на одной руде навсегда.
void OreMinerV2::botAbort(const char *why, Actor *player, uint64_t now,
                          bool isTransient) {
  spdlog::warn("[OreMinerV2][Bot] пропуск руды{}: {}", isTransient ? " (временно)" : "",
               why);
  ChatUtils::displayClientMessage(fmt::format(
      "§7[OreMinerV2] §cBot§7: {} — {}", why,
      isTransient ? "руду не хороним, вернёмся после прогрузки чанков"
                  : "пропускаю эту руду"));

  if (mBotPhase == BotPhase::HumanMining)
    botStopHuman(player);
  else
    mBotShouldRotate = false;

  if (isTransient && mBotTarget.x != INT_MAX) {
    // Временный пропуск (чанки не прогрузились / сервер откатил позицию):
    // руду НЕ помечаем сломанной и весь кластер не хороним. Цель убираем из
    // найденного (сканер вернёт её, когда чанк придёт), кластер сбрасываем
    // и даём паузу — иначе тот же блок закрутит цикл телепортов в пустоту.
    removeBlockIncremental(mBotTarget);
    mCurrentCluster.clear();
    mCurrentClusterIdx = 0;
    mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
    mState = MineState::Idle;
    mTickDelay = 2;
    mPauseUntil = now + 1500;
  } else if (mBotTarget.x != INT_MAX) {
    mMinedPositions.insert(mBotTarget);
    if (mBotTargetIdx >= 0 && mCurrentClusterIdx == mBotTargetIdx &&
        mBotTargetIdx < static_cast<int>(mCurrentCluster.size()) &&
        mCurrentCluster[mBotTargetIdx] == mBotTarget)
      mCurrentClusterIdx++;
  }

  if (!isTransient && mBot.mValue && mBotTargetIdx >= 0 &&
      mState == MineState::Mining &&
      mCurrentClusterIdx < static_cast<int>(mCurrentCluster.size())) {
    // Жила не закончилась — сессия продолжается со следующего блока:
    // DecideNext сам решит, годится ли текущая ямка (тогда gm не трогаем
    // вообще), или всё же нужна новая ямка через креатив. Раньше каждый
    // сбой/блок уводил в креатив и обратно — цацки на ровном месте.
    mBotPhase = BotPhase::DecideNext;
    mBotShouldRotate = false;
    return;
  }

  mBotPhase = BotPhase::EnsureCreativeAfter;
  mBotGmSent = false;
  mBotGmRetries = 0;
  mBotGmSentAt = 0;
  mBotPhaseAt = 0;
  mBotPhaseStart = now;
}

int OreMinerV2::botFaceTowardPocket() {
  const glm::ivec3 feet(static_cast<int>(std::floor(mBotPocketStand.x)),
                        static_cast<int>(std::floor(mBotPocketStand.y)),
                        static_cast<int>(std::floor(mBotPocketStand.z)));
  const glm::ivec3 dir = feet - mBotTarget;
  for (const auto &[face, off] : BlockUtils::blockFaceOffsets) {
    if (static_cast<int>(off.x) == dir.x &&
        static_cast<int>(off.y) == dir.y &&
        static_cast<int>(off.z) == dir.z)
      return face;
  }
  return 1;
}

bool OreMinerV2::botTargetPresent() {
  if (mBotTarget.x == INT_MAX)
    return false;
  auto *src = ClientInstance::get() ? ClientInstance::get()->getBlockSource()
                                    : nullptr;
  if (!src)
    return false;
  Block *b = nullptr;
  if (!TRY_CALL([&]() { b = src->getBlock(mBotTarget); }) || !b || !b->mLegacy)
    return false;
  return !b->mLegacy->isAir();
}

bool OreMinerV2::botCanMineFromHere(Actor *player) {
  if (!player || !player->getPos() || mBotTarget.x == INT_MAX)
    return false;
  // Нужна открытая грань, иначе сервер ломание не примет как честное.
  if (BlockUtils::getExposedFace(mBotTarget) == -1)
    return false;
  const glm::vec3 eye = *player->getPos() + glm::vec3(0.f, 1.62f, 0.f);
  if (glm::distance(eye, glm::vec3(mBotTarget) + glm::vec3(0.5f)) > 5.f)
    return false;
  auto *src = ClientInstance::get() ? ClientInstance::get()->getBlockSource()
                                    : nullptr;
  if (!src)
    return false;
  bool ok = false;
  TRY_CALL([&]() {
    Block *b = src->getBlock(mBotTarget);
    if (!b || !b->mLegacy || b->mLegacy->isAir())
      return;
    const glm::vec3 pp = *player->getPos();
    const glm::ivec3 feet(static_cast<int>(std::floor(pp.x)),
                          static_cast<int>(std::floor(pp.y)),
                          static_cast<int>(std::floor(pp.z)));
    const glm::ivec3 head = feet + glm::ivec3(0, 1, 0);
    const glm::ivec3 fl = feet - glm::ivec3(0, 1, 0);
    if (!BlockUtils::isAirBlock(feet) || !BlockUtils::isAirBlock(head) ||
        BlockUtils::isAirBlock(fl))
      return;
    Block *fb = src->getBlock(fl);
    if (!fb || !fb->mLegacy)
      return;
    const int fid = fb->mLegacy->getBlockId();
    if (fid >= 8 && fid <= 11) // жидкость под ногами — не стоим
      return;
    ok = true;
  });
  return ok;
}

// Стоим ли уже в ямке, годной для этой руды (2 воздуха, твёрдый пол, руда
// рядом по горизонтали или под ногами). Используется, чтобы не копать новую
// ямку для следующего блока того же кластера и не дёргать креатив зря.
bool OreMinerV2::botStandingPocketOk(Actor *player, glm::vec3 *standOut) {
  if (!player || !player->getPos() || mBotTarget.x == INT_MAX)
    return false;

  bool ok = false;
  glm::ivec3 feet{};
  TRY_CALL([&]() {
    const glm::vec3 pp = *player->getPos();
    feet = glm::ivec3(static_cast<int>(std::floor(pp.x)),
                      static_cast<int>(std::floor(pp.y)),
                      static_cast<int>(std::floor(pp.z)));
    const glm::ivec3 d = feet - mBotTarget;
    const bool horiz = (std::abs(d.x) + std::abs(d.z) == 1 && d.y == 0);
    const bool top = (d.x == 0 && d.z == 0 && d.y == 1);
    if (!horiz && !top)
      return;
    const glm::ivec3 head = feet + glm::ivec3(0, 1, 0);
    const glm::ivec3 floorPos = feet - glm::ivec3(0, 1, 0);
    if (!BlockUtils::isAirBlock(feet) || !BlockUtils::isAirBlock(head))
      return;
    // Пол должен быть твёрдым и не жидким: на нём стоим после смены режима.
    if (BlockUtils::isAirBlock(floorPos))
      return;
    auto *src = ClientInstance::get()->getBlockSource();
    if (!src)
      return;
    Block *fb = src->getBlock(floorPos);
    if (!fb || !fb->mLegacy)
      return;
    const int fid = fb->mLegacy->getBlockId();
    if (fid >= 8 && fid <= 11)
      return;
    ok = true;
  });

  if (ok && standOut)
    *standOut = glm::vec3(feet.x + 0.5f, static_cast<float>(feet.y) + 0.01f,
                          feet.z + 0.5f);
  return ok;
}

// Телепорт «об стенку»: приземляемся только туда, где две ячейки (ноги и
// голова) — воздух/выкапываемый, а третья снизу — твёрдый пол. Пол может
// быть самой рудой («на руде») — это легально: мы просто стоим на ней.
// Но НИКОГДА не телепортируемся в ямку, где пол — жидкость или воздух:
// там игрок падает в дыру/воду и ломание выглядит как баг.
bool OreMinerV2::botPocketCellsOk(const glm::ivec3 &feet) {
  auto *src = ClientInstance::get() ? ClientInstance::get()->getBlockSource()
                                    : nullptr;
  if (!src)
    return false;
  auto cellAirOrDiggable = [&](const glm::ivec3 &p) -> bool {
    Block *b = nullptr;
    if (!TRY_CALL([&]() { b = src->getBlock(p); }) || !b || !b->mLegacy)
      return false;
    if (b->mLegacy->isAir())
      return true;
    const int id = b->mLegacy->getBlockId();
    if (id == 7 || (id >= 8 && id <= 11)) // bedrock / жидкости
      return false;
    if (isEnabledOre(id))
      return false;
    for (const auto &cp : mCurrentCluster)
      if (cp == p)
        return false;
    return true;
  };
  const glm::ivec3 head = feet + glm::ivec3(0, 1, 0);
  const glm::ivec3 fl = feet - glm::ivec3(0, 1, 0);
  if (!cellAirOrDiggable(feet) || !cellAirOrDiggable(head))
    return false;
  Block *fb = nullptr;
  if (!TRY_CALL([&]() { fb = src->getBlock(fl); }) || !fb || !fb->mLegacy ||
      fb->mLegacy->isAir())
    return false;
  const int fid = fb->mLegacy->getBlockId();
  if (fid >= 8 && fid <= 11)
    return false;
  return true;
}

// Выбор и выкапывание ямки в креативе. Соседние блоки ломаются обычным
// инста-путём модуля (в креативе это законно), но сама цель и вообще любые
// руды не трогаются: кандидат, где в ямке стоит руда, отбрасывается целиком.
// Предпочтение: горизонтальные ямки (пол — блок под ногами), затем «на руде».
bool OreMinerV2::botBuildPocket(Actor *player, glm::vec3 &standOut) {
  auto *ci = ClientInstance::get();
  if (!ci || !player || mBotTarget.x == INT_MAX)
    return false;
  auto *src = ci->getBlockSource();
  if (!src)
    return false;

  const glm::vec3 pp = player->getPos() ? *player->getPos()
                                        : glm::vec3(mBotTarget);

  // 0 — воздух, 1 — можно выкопать в креативе, -1 — нельзя/нельзя трогать.
  auto cellState = [&](const glm::ivec3 &p) -> int {
    Block *b = nullptr;
    const bool okk = TRY_CALL([&]() { b = src->getBlock(p); });
    if (!okk || !b || !b->mLegacy)
      return -1;
    if (b->mLegacy->isAir())
      return 0;
    const int id = b->mLegacy->getBlockId();
    if (id == 7)
      return -1; // bedrock
    if (id >= 8 && id <= 11)
      return -1; // жидкости
    if (isEnabledOre(id))
      return -1; // руды в креативе не ломаем — дропа не будет
    for (const auto &cp : mCurrentCluster)
      if (cp == p)
        return -1;
    return 1;
  };

  auto floorOk = [&](const glm::ivec3 &p) -> bool {
    Block *b = nullptr;
    const bool okk = TRY_CALL([&]() { b = src->getBlock(p); });
    if (!okk || !b || !b->mLegacy || b->mLegacy->isAir())
      return false;
    const int id = b->mLegacy->getBlockId();
    return !(id >= 8 && id <= 11);
  };

  struct Cand {
    glm::ivec3 feet;
    float score;
  };
  std::vector<Cand> cands;
  auto consider = [&](const glm::ivec3 &feet, float base) {
    const glm::ivec3 head = feet + glm::ivec3(0, 1, 0);
    const glm::ivec3 fl = feet - glm::ivec3(0, 1, 0);
    const int fs = cellState(feet);
    const int hs = cellState(head);
    if (fs < 0 || hs < 0 || !floorOk(fl))
      return;
    float score = base + (fs == 0 ? 25.f : 0.f) + (hs == 0 ? 25.f : 0.f);
    score -= glm::distance(pp, glm::vec3(feet) + glm::vec3(0.5f)) * 0.05f;
    cands.push_back({feet, score});
  };

  static const glm::ivec3 kDirs[4] = {{1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
  for (const auto &d : kDirs)
    consider(mBotTarget + d, 100.f);
  consider(mBotTarget + glm::ivec3(0, 1, 0), 10.f); // стоим на самой руде

  std::sort(cands.begin(), cands.end(),
            [](const Cand &a, const Cand &b) { return a.score > b.score; });

  for (const auto &c : cands) {
    const glm::ivec3 head = c.feet + glm::ivec3(0, 1, 0);
    bool dug = true;
    for (const glm::ivec3 cell : {c.feet, head}) {
      if (cellState(cell) == 1 && !mineBlockAtPos(cell, player)) {
        dug = false;
        break;
      }
    }
    if (!dug)
      continue;
    // После копки клиент локально сам очистил блоки — проверяем ямку.
    if (BlockUtils::isAirBlock(c.feet) && BlockUtils::isAirBlock(head)) {
      standOut = glm::vec3(c.feet.x + 0.5f,
                           static_cast<float>(c.feet.y) + 0.01f,
                           c.feet.z + 0.5f);
      return true;
    }
  }
  return false;
}

void OreMinerV2::botSendStartDestroy(Actor *player) {
  if (!player || mBotTarget.x == INT_MAX)
    return;
  auto *ci = ClientInstance::get();
  auto *sender = ci ? ci->getPacketSender() : nullptr;
  if (!sender)
    return;
  auto pkt = MinecraftPackets::createPacket<PlayerActionPacket>();
  if (!pkt)
    return;
  pkt->mPos = mBotTarget;
  pkt->mResultPos = mBotTarget;
  pkt->mFace = mBotFace;
  pkt->mAction = static_cast<PlayerActionType>(0); // StartDestroyBlock
  pkt->mRuntimeId = player->getRuntimeID();
  pkt->mtIsFromServerPlayerMovementSystem = false;
  sender->sendToServer(pkt.get());
}

void OreMinerV2::botSendStopDestroy(Actor *player) {
  if (!player || mBotTarget.x == INT_MAX)
    return;
  auto *ci = ClientInstance::get();
  auto *sender = ci ? ci->getPacketSender() : nullptr;
  if (!sender)
    return;
  auto pkt = MinecraftPackets::createPacket<PlayerActionPacket>();
  if (!pkt)
    return;
  pkt->mPos = mBotTarget;
  pkt->mResultPos = mBotTarget;
  pkt->mFace = mBotFace;
  pkt->mAction = PlayerActionType::StopDestroyBlock;
  pkt->mRuntimeId = player->getRuntimeID();
  pkt->mtIsFromServerPlayerMovementSystem = false;
  sender->sendToServer(pkt.get());
}

// Финиш после честного времени: StopDestroy + Destroy-транзакция +
// локальное предсказание. Подтверждение — в HumanMining по mBotSawAir.
bool OreMinerV2::botSendFinishDestroy(Actor *player) {
  if (!player || !player->getPos() || mBotTarget.x == INT_MAX)
    return false;
  auto *ci = ClientInstance::get();
  auto *sender = ci ? ci->getPacketSender() : nullptr;
  if (!sender)
    return false;
  auto *supplies = player->getSupplies();
  auto *container = supplies ? supplies->getContainer() : nullptr;
  if (!container || mBotToolSlot < 0 || mBotToolSlot > 35)
    return false;
  ItemStack *item = container->getItem(mBotToolSlot);
  if (!item || !item->mItem || item->mCount <= 0)
    return false;

  botSendStopDestroy(player);

  auto txn = MinecraftPackets::createPacket<InventoryTransactionPacket>();
  if (!txn)
    return false;
  auto cit = std::make_unique<ItemUseInventoryTransaction>();
  cit->mActionType = ItemUseInventoryTransaction::ActionType::Destroy;
  cit->mSlot = mBotToolSlot;
  cit->mItemInHand = NetworkItemStackDescriptor(*item);
  cit->mBlockPos = mBotTarget;
  cit->mFace = mBotFace;
  cit->mTargetBlockRuntimeId = 0;
  cit->mPlayerPos = *player->getPos();
  cit->mClickPos = glm::vec3(0.5f, 1.0f, 0.5f);
  txn->mTransaction = std::move(cit);
  sender->sendToServer(txn.get());

  TRY_CALL([&]() { BlockUtils::clearBlock(mBotTarget); });
  return true;
}

void OreMinerV2::botBeginHumanMining(Actor *player, uint64_t now) {
  auto *src = ClientInstance::get()->getBlockSource();
  Block *b = nullptr;
  bool ok = false;
  if (src)
    ok = TRY_CALL([&]() { b = src->getBlock(mBotTarget); });
  if (!ok || !b || !b->mLegacy || b->mLegacy->isAir()) {
    // Блок читается воздухом. Чанки вокруг прогружены — руда правда ушла
    // (сломали до нас), честно закрываем цикл. Чанков нет — это НЕ поломка:
    // клиент просто не видит блок, а прежняя ветка тут же засчитывала
    // «сломал» и уходила в креатив. Временный пропуск без захоронения руды.
    if (chunksReadyAround(glm::vec3(mBotTarget) + glm::vec3(0.5f), 1))
      botFinishMined(player, now, true);
    else
      botAbort("руда не видна — чанки ещё не прогрузились", player, now, true);
    return;
  }

  auto *supplies = player ? player->getSupplies() : nullptr;
  auto *container = supplies ? supplies->getContainer() : nullptr;
  if (!supplies || !container) {
    botAbort("нет доступа к инвентарю", player, now);
    return;
  }

  mBotPrevSlot = supplies->mSelectedSlot;
  int tool = ItemUtils::getBestBreakingTool(b, true);
  if (tool < 0 || tool > 35)
    tool = mBotPrevSlot;
  ItemStack *ts = (tool >= 0 && tool < 36) ? container->getItem(tool) : nullptr;
  if (!ts || !ts->mItem)
    tool = mBotPrevSlot;
  mBotToolSlot = tool;
  supplies->mSelectedSlot = tool;

  // Сервер считает время ломания по предмету в руке по ЕГО данным: без
  // пакета экипировки он ждёт скорость от того, что было в руке раньше, и
  // откатывает «слишком быстрое» для него ломание. Шлём явно.
  if (tool != mBotPrevSlot) {
    if (auto *sender = ClientInstance::get()->getPacketSender()) {
      auto eq = PacketUtils::createMobEquipmentPacket(tool);
      if (eq)
        sender->sendToServer(eq.get());
    }
  }

  const int face = BlockUtils::getExposedFace(mBotTarget);
  mBotFace = face != -1 ? face : botFaceTowardPocket();

  float rate = ItemUtils::getDestroySpeed(tool, b);
  if (!(rate > 0.f))
    rate = 0.01f;
  if (rate > 1.f)
    rate = 1.f;
  // Реальное время ломания этого блока этим инструментом + 2 тика запаса:
  // ровно столько ждёт обычный игрок, флагу «быстро сломал» не за что цепляться.
  mBotRequiredTicks = static_cast<int>(std::ceil(1.0f / rate)) + 2;
  if (mBotRequiredTicks < 3)
    mBotRequiredTicks = 3;
  mBotMineTicks = 0;
  mBotSwingTick = 99;
  ++mBotMineAttempts;
  mBotSawAir = false;
  mBotSawAirAt = 0;
  mBotAirborneTicks = 0;

  botSendStartDestroy(player);
  if (mSwing.mValue) {
    player->swing();
    mBotSwingTick = 0;
  }
  mBotShouldRotate = true;
  if (player->getPos())
    mLastMineDist = glm::distance(*player->getPos(),
                                  glm::vec3(mBotTarget) + glm::vec3(0.5f));
  mBotPhase = BotPhase::HumanMining;
  spdlog::info("[OreMinerV2][Bot] ломаю по-человечески: ~{} тиков (rate {:.4f}) "
               "руду {} {} {}, инструмент — слот {}",
               mBotRequiredTicks, rate, mBotTarget.x, mBotTarget.y,
               mBotTarget.z, tool);
}

// Сервер откатил сломанный блок: откатываем наш прогресс ломания, даём
// серверу паузу и пробуем ещё раз с тем же инструментом и с той же позиции
// (мы всё ещё в выживании; креатив не трогаем). После исчерпания попыток
// цель сдаётся в общий пропуск руды, а не уходит в вечный цикл.
void OreMinerV2::botRollbackRetry(Actor *player, uint64_t now) {
  spdlog::warn("[OreMinerV2][Bot] сервер откатил блок {} {} {} (попытка {}/{})",
               mBotTarget.x, mBotTarget.y, mBotTarget.z, mBotMineAttempts,
               kBotMaxMineAttempts);
  botStopHuman(player);
  mBotSawAir = false;
  mBotSawAirAt = 0;
  mBotMineTicks = 0;
  mBotAirborneTicks = 0;
  if (mBotMineAttempts >= kBotMaxMineAttempts) {
    botAbort("сервер откатывает ломание этой руды", player, now);
    return;
  }
  mBotRetryAt = now + kBotRetryPauseMs;
  mBotPhase = BotPhase::RetryWait;
  mLastBusyAt = now;
}

// Цель сломана (или уже была воздух): разрушение уже произошло выше, здесь —
// общая с обычной копкой бухгалтерия и старт проверки дропа.
void OreMinerV2::botFinishMined(Actor *player, uint64_t now,
                                bool alreadyBroken) {
  const BlockPos target = mBotTarget;
  const int seenId = mBotSeenId;
  const bool decides = mBotDecides;
  const int face = mBotFace;

  // !alreadyBroken — осталась страховка для начального состояния «блок уже
  // ушёл до ломания» (бот зашёл, блок успел исчезнуть): в этом случае
  // обычного разрушения уже не произошло, просто честно закрываем цикл.
  // В нормальном пути HumanMining приходит сюда только после того, как
  // ванильный клиент сам сломал блок (alreadyBroken=true).
  if (!alreadyBroken) {
    TRY_CALL([&]() { BlockUtils::destroyBlock(target, face, false); });
  }
  botStopHuman(player); // stopDestroy + вернуть слот

  if (player) {
    auto *supplies = player->getSupplies();
    auto *container = supplies ? supplies->getContainer() : nullptr;
    if (container)
      dropJunkHere(container); // Auto Drop — как в mineBlockAtPos, мы у руды
  }

  mBlocksMined++;
  mLastBusyAt = now;
  mLastMinedAt = now;
  // Пауза Speed перед следующей рудой — как в обычной копке: без неё блоки
  // кластера шли один за другим сразу после смены режима туда-сюда.
  mTickDelay = (std::max)(mTickDelay, static_cast<int>(mSpeed.mValue));
  mCurrentTarget = target;
  if (mSinceLastDrop.size() > 1024)
    mSinceLastDrop.erase(mSinceLastDrop.begin(), mSinceLastDrop.begin() + 512);
  mSinceLastDrop.push_back(target);
  mMinedPositions.insert(target);
  if (mBotTargetIdx >= 0 && mCurrentClusterIdx == mBotTargetIdx &&
      mBotTargetIdx < static_cast<int>(mCurrentCluster.size()) &&
      mCurrentCluster[mBotTargetIdx] == target)
    mCurrentClusterIdx++;

  InvSnapshot before = std::move(mBotBefore);
  mBotBefore.clear();
  // Дроп проверяем общим механизмом: pollCheck в тике идёт раньше botTick,
  // поэтому «обратно в креатив» случится только после вердикта.
  startCheck(target, seenId, decides, std::move(before));

  // В креатив сразу после блока НЕ уходим: DecideNext продолжит сессию
  // со следующим блоком жилы/области прямо из выживания (креатив — только
  // когда копать нечего или нужна ямка в другом месте). Иначе на каждый
  // блок: gm в креатив -> проверка ямки -> gm в выживание -> копка.
  mBotPhase = BotPhase::DecideNext;
  mBotShouldRotate = false;
}

void OreMinerV2::botTick(Actor *player, uint64_t now) {
  if (!player)
    return;

  // Bot выключили на ходу — аккуратно свернуть цикл (режим вернём после).
  if (!mBot.mValue && mBotPhase != BotPhase::EnsureCreativeAfter)
    botAbort("Bot выключен", player, now);

  switch (mBotPhase) {
  case BotPhase::None:
    return;

  case BotPhase::EnsureCreative: {
    glm::vec3 stand;
    bool pocketOk = botStandingPocketOk(player, &stand);
    if (!pocketOk && botCanMineFromHere(player)) {
      // Ямка не вплотную к этому блоку, но он в пределах досягаемости с
      // текущего места (соседний блок той же жилы): креатив и новую ямку
      // не трогаем — копка продолжит сессию прямо отсюда, из выживания.
      stand = *player->getPos();
      pocketOk = true;
    }
    if (pocketOk && chunksReadyAround(stand, 1)) {
      // Уже стоим в ямке у этой руды — соседей копать не надо, сразу вниз.
      mBotPocketStand = stand;
      mBotPhase = BotPhase::EnsureSurvival;
      mBotPhaseStart = now;
      mBotPhaseAt = 0;
      mBotGmSent = false;
      mBotGmRetries = 0;
      mBotGmSentAt = 0;
      return;
    }
    if (botGameType(player) == 1) {
      mBotPhase = BotPhase::PickPocket;
      return;
    }
    if (!botWaitGameType(1, now))
      botAbort("не зашёл креатив по команде в чат", player, now);
    return;
  }

  case BotPhase::PickPocket: {
    if (botGameType(player) != 1) {
      mBotPhase = BotPhase::EnsureCreative;
      return;
    }
    // Чанки вокруг цели — ДО копки ямки: иначе mineBlockAtPos «ломает»
    // клетки только локально (clearBlock), сервер их не принимает, а
    // ямка получается фальшивой и телепорт в неё — в воздух/камень.
    if (!chunksReadyAround(glm::vec3(mBotTarget) + glm::vec3(0.5f), 1)) {
      if (mBotPhaseAt == 0)
        mBotPhaseAt = now;
      if (now - mBotPhaseAt >= kBotChunkWaitMs) {
        mBotPhaseAt = 0;
        botAbort("чанки вокруг руды не прогрузились", player, now, true);
      }
      return;
    }
    mBotPhaseAt = 0;
    glm::vec3 stand;
    if (!botBuildPocket(player, stand)) {
      botAbort("не нашёл ямку рядом с рудой", player, now);
      return;
    }
    ++mBotPocketTries;
    // «Об стенку» здесь запрещён: проверяем, что ямка по-прежнему чистая,
    // и только потом телепортируемся. Сервер мог откатить выкопанные блоки.
    const glm::ivec3 feet(static_cast<int>(std::floor(stand.x)),
                            static_cast<int>(std::floor(stand.y)),
                            static_cast<int>(std::floor(stand.z)));
    if (!botPocketCellsOk(feet)) {
      if (mBotPocketTries >= kBotMaxPocketTries)
        botAbort("ямка рядом с рудой не держится (сервер откатывает)", player, now);
      else
        mBotPhase = BotPhase::PickPocket;
      return;
    }
    mBotPocketStand = stand;
    if (!player->getPos()) {
      botAbort("нет позиции игрока", player, now, true);
      return;
    }
    const glm::vec3 pp = *player->getPos();
    // Сторож координат не должен принять наш телепорт за серверный скачок.
    OreMinerV2Impl::hiddenQuiet(now + 2500);
    straightLineTP(pp, stand, true);
    player->setPosition(stand);
    if (auto *sv = player->getStateVectorComponent())
      sv->mVelocity = glm::vec3(0.f);
    OreMinerV2Impl::hiddenOwnHop(stand);
    OreMinerV2Impl::hiddenQuiet(now + 2500);
    // Голова — на руду уже в пакетах движения.
    {
      const glm::vec3 eye = stand + glm::vec3(0.f, 1.62f, 0.f);
      const AABB box(mBotTarget, glm::vec3(1.f, 1.f, 1.f));
      const glm::vec2 r = MathUtils::getRots(eye, box);
      mRots = {r.x, r.y, r.y};
      TRY_CALL([&]() {
        if (auto *rot = player->getActorRotationComponent()) {
          rot->mPitch = r.x;
          rot->mYaw = r.y;
        }
      });
    }
    mBotPhase = BotPhase::EnsureSurvival;
    mBotPhaseStart = now;
    mBotPhaseAt = 0;
    mBotGmSent = false;
    mBotGmRetries = 0;
    mBotGmSentAt = 0;
    return;
  }

  case BotPhase::EnsureSurvival: {
    if (player->getPos() &&
        glm::distance(*player->getPos(), mBotPocketStand) > 3.f &&
        now - mBotPhaseStart > 600) {
      botAbort("сервер не пустил в ямку (откат)", player, now, true);
      return;
    }
    if (botGameType(player) == 0) {
      if (mBotPhaseAt == 0)
        mBotPhaseAt = now;
      bool grounded = false;
      TRY_CALL([&]() { grounded = player->isOnGround(); });
      if ((now - mBotPhaseAt >= kBotSettleMs && grounded) ||
          now - mBotPhaseStart > kBotGroundTimeoutMs) {
        // Копаем только если цель реально видна клиенту и чанки вокруг
        // ямки прогружены. Раньше по тайм-ауту копка стартовала вслепую:
        // блок читался воздухом, модуль «успешно ломал» пустоту, уходил
        // в креатив, а руда оставалась целой (и хоронилась как сломанная).
        if (botTargetPresent() && chunksReadyAround(mBotPocketStand, 1)) {
          botBeginHumanMining(player, now);
        } else if (now - mBotPhaseStart >= kBotChunkWaitMs) {
          botAbort("после телепорта руда/чанки не видны", player, now, true);
        }
        // Иначе ждём чанки — фаза ещё не исчерпала kBotChunkWaitMs.
      }
      return;
    }
    mBotPhaseAt = 0;
    if (!botWaitGameType(0, now))
      botAbort("не зашёл в выживание по команде в чат", player, now);
    return;
  }

  case BotPhase::RetryWait: {
    // Пауза после отката сервера — даём серверу «выдохнуть», затем ломаем
    // заново тем же обычным путём (пока стоим в той же ямке, в выживании).
    if (now < mBotRetryAt)
      return;
    if (botGameType(player) != 0)
      mBotPhase = BotPhase::EnsureSurvival;
    else
      botBeginHumanMining(player, now);
    return;
  }

  case BotPhase::HumanMining: {
    auto *src = ClientInstance::get()->getBlockSource();
    Block *b = nullptr;
    bool ok = false;
    if (src)
      ok = TRY_CALL([&]() { b = src->getBlock(mBotTarget); });
    const bool isAir = ok && (!b || !b->mLegacy || b->mLegacy->isAir());
    if (!player->getPos()) {
      botAbort("нет позиции игрока", player, now, true);
      return;
    }
    if (glm::distance(*player->getPos(),
                      glm::vec3(mBotTarget) + glm::vec3(0.5f)) > 6.f) {
      botAbort("игрока откатило от руды", player, now, true);
      return;
    }
    if (mBotAirborneTicks >= 5) {
      botAbort("не встал на землю в ямке — не ломаю в воздухе", player, now,
               true);
      return;
    }
    if (isAir) {
      // Блок пропал из мира. Ванильный клиент гасит его сам, как только
      // прогресс доходит до 1 (предсказание), — и ВСЕГДА после этого делает
      // «стоп»-действие. На сервер это разрушение уходит цепочкой
      // crack action-ов за несколько тиков, а не мгновенно. Сервер может
      // принять ломание (блок останется воздухом) или откатить его
      // (блок вернётся). Ждём kBotRollbackConfirmMs: блок вернулся — откат;
      // остался воздухом — он сломан по-настоящему.
      if (!mBotSawAir) {
        // Наш финиш ещё не уходил (mBotSawAir ставит только он да
        // confirm-путь ниже): воздух ДО финиша — не наша поломка. Чанки
        // вокруг не прогружены — блок просто не читается: ждём (метка в
        // mBotSawAirAt, флаг не ставим), по тайм-ауту временный пропуск.
        // Раньше здесь воздух сразу считался «предсказанием» и через
        // kBotRollbackConfirmMs копка засчитывалась при целой руде.
        if (!chunksReadyAround(glm::vec3(mBotTarget) + glm::vec3(0.5f), 1)) {
          if (mBotSawAirAt == 0)
            mBotSawAirAt = now;
          if (now - mBotSawAirAt >= kBotChunkWaitMs) {
            mBotSawAirAt = 0;
            botAbort("чанки вокруг руды выгрузились при копке", player, now,
                     true);
          }
          mLastBusyAt = now;
          return;
        }
        // Чанки на месте, а блок — воздух: ушёл извне до нашего финиша.
        mBotSawAir = true;
        mBotSawAirAt = now;
        botStopHuman(player);
        mLastBusyAt = now;
        return;
      }
      if (now - mBotSawAirAt >= kBotRollbackConfirmMs) {
        botFinishMined(player, now, true);
      }
      mLastBusyAt = now;
      return;
    }
    if (mBotSawAir) {
      // Блок вернулся после предсказания — сервер его откатил. Ломать
      // заново той же обычной дорогой, а не «почти сломался».
      botRollbackRetry(player, now);
      mLastBusyAt = now;
      return;
    }
    mBotSawAirAt = 0; // блок снова виден — метка ожидания чанков не нужна
    mBotShouldRotate = true;
    ++mBotMineTicks;
    ++mBotSwingTick;
    if (mSwing.mValue && mBotSwingTick >= 4) {
      player->swing();
      mBotSwingTick = 0;
    }
    // Пакетное ломание в человеческом темпе: StartDestroy ушёл в
    // botBeginHumanMining, здесь истекает РЕАЛЬНОЕ время ломания по
    // скорости игры (rate берётся из GameMode::getDestroyRate), затем
    // финиш пакетом. Ручной continueDestroyBlock прогресс не крутил,
    // а инста-Destroy по таймеру без Start сервер откатывал.
    bool groundedNow = false;
    TRY_CALL([&]() { groundedNow = player->isOnGround(); });
    if (groundedNow)
      mBotAirborneTicks = 0;
    else
      ++mBotAirborneTicks;
    if (mBotMineTicks >= mBotRequiredTicks) {
      if (!botSendFinishDestroy(player)) {
        botRollbackRetry(player, now);
        mLastBusyAt = now;
        return;
      }
      // Предсказание сделано (блок локально воздух) — подтверждение
      // или откат обработают ветки выше по mBotSawAir.
      mBotSawAir = true;
      mBotSawAirAt = now;
      mLastBusyAt = now;
    }
    return;
  }

  case BotPhase::DecideNext: {
    // Сессия одного захода: блок/жила только что закончены. Сначала —
    // следующий блок той же жилы, затем любая ближайшая руда в области
    // досягаемости; креатив — только когда и то и другое кончилось или
    // текущая позиция для следующего блока не годится (это разрулит
    // EnsureCreative: ямка вплотную/досягаемость -> сразу в выживание,
    // иначе gm в креатив за новой ямкой).
    if (!mBot.mValue) {
      mBotPhase = BotPhase::EnsureCreativeAfter;
      mBotGmSent = false;
      mBotGmRetries = 0;
      mBotGmSentAt = 0;
      mBotPhaseAt = 0;
      mBotPhaseStart = now;
      return;
    }

    auto *src = ClientInstance::get() ? ClientInstance::get()->getBlockSource()
                                      : nullptr;
    if (!src)
      return;

    // 1) Следующий блок текущего кластера.
    while (mCurrentClusterIdx >= 0 &&
           mCurrentClusterIdx < static_cast<int>(mCurrentCluster.size())) {
      const BlockPos p = mCurrentCluster[mCurrentClusterIdx];
      if (mMinedPositions.contains(p) || mBlacklistedPositions.contains(p)) {
        mCurrentClusterIdx++;
        continue;
      }
      Block *b = nullptr;
      const bool okb = TRY_CALL([&]() { b = src->getBlock(p); });
      if (!okb || !b || !b->mLegacy || b->mLegacy->isAir()) {
        mMinedPositions.insert(p);
        mCurrentClusterIdx++;
        continue;
      }
      InvSnapshot before = getInventorySnapshot();
      if (!botBeginTarget(p, b->mLegacy->getBlockId(), false, player,
                          std::move(before))) {
        mMinedPositions.insert(p);
        mCurrentClusterIdx++;
        continue;
      }
      mState = MineState::Mining;
      return; // ведёт EnsureCreative (без gm, если ямка годится)
    }

    // 2) Кластер кончился — ближайшая найденная руда (в области, где
    //    стоим, или следующая цель вдали — её подберёт обычный цикл:
    //    креатив -> ямка -> телепорт -> выживание).
    if (player->getPos()) {
      auto cluster = findNearestCluster(*player->getPos(), mMinedPositions);
      if (!cluster.empty()) {
        mCurrentCluster = cluster;
        mCurrentClusterIdx = 0;
        auto it = mFilteredBlocks.find(mCurrentCluster[0]);
        mCurrentClusterOreId =
            (it != mFilteredBlocks.end() && it->second.block &&
             it->second.block->mLegacy)
                ? it->second.block->mLegacy->getBlockId()
                : 0;
        const BlockPos fp = mCurrentCluster[0];
        Block *fb = nullptr;
        const bool okf = TRY_CALL([&]() { fb = src->getBlock(fp); });
        if (okf && fb && fb->mLegacy && !fb->mLegacy->isAir()) {
          InvSnapshot before = getInventorySnapshot();
          mClusterNo++;
          mClusterReal = mClusterFake = mClusterNoDrop = 0;
          if (botBeginTarget(fp, fb->mLegacy->getBlockId(), true, player,
                             std::move(before))) {
            mState = MineState::Mining;
            return; // ведёт EnsureCreative, как и первый блок кластера
          }
        }
        mMinedPositions.insert(fp);
        mCurrentCluster.clear();
        mCurrentClusterIdx = 0;
      }
    }

    // 3) Копать нечего — обратно в креатив и сброс цели.
    mState = MineState::Idle;
    mCurrentCluster.clear();
    mCurrentClusterIdx = 0;
    mBotPhase = BotPhase::EnsureCreativeAfter;
    mBotGmSent = false;
    mBotGmRetries = 0;
    mBotGmSentAt = 0;
    mBotPhaseAt = 0;
    mBotPhaseStart = now;
    mBotShouldRotate = false;
    return;
  }

  case BotPhase::EnsureCreativeAfter: {
    if (botGameType(player) == 1) {
      botResetTarget();
      mBotPhase = BotPhase::None;
      return;
    }
    if (!botWaitGameType(1, now)) {
      ChatUtils::displayClientMessage(
          "§7[OreMinerV2] §cBot§7: не удалось вернуть креатив — проверь "
          "команду в чат (Bot Creative Cmd)");
      botResetTarget();
      mBotPhase = BotPhase::None;
    }
    return;
  }
  }
}

// =============================================================
// MINE BLOCK — chain TP → destroy → chain TP back (optional)
// =============================================================

bool OreMinerV2::mineBlockAtPos(const BlockPos &pos, Actor *player) {
  mJustDropped.clear();
  auto sender = ClientInstance::get()->getPacketSender();
  if (!sender) return false;
  auto source = ClientInstance::get()->getBlockSource();
  if (!source) return false;

  Block *block = source->getBlock(pos);
  if (!block || block->mLegacy->isAir()) return false;

  int face = BlockUtils::getExposedFace(pos);
  if (face == -1) face = 1;

  auto supplies = player->getSupplies();
  if (!supplies) return false;
  auto container = supplies->getContainer();
  if (!container) return false;

  int bestTool = ItemUtils::getBestBreakingTool(block, true);
  int oldSlot = supplies->mSelectedSlot;
  glm::vec3 pp = *player->getPos();
  glm::vec3 mp = glm::vec3(pos.x + 0.5f, pos.y + 2.62f, pos.z + 0.5f);
  // Дистанция «от меня до руды» — для дампа (d=) и совета по Max Distance.
  mLastMineDist = glm::distance(pp, glm::vec3(pos) + glm::vec3(0.5f));

  // 1) TP to block
  straightLineTP(pp, mp, true);

  // 2) Equip
  if (bestTool != oldSlot) {
    auto eq = PacketUtils::createMobEquipmentPacket(bestTool);
    sender->sendToServer(eq.get());
  }

  // 3) Swing
  if (mSwing.mValue) player->swing();

  // 4) StartDestroyBlock
  auto sp = MinecraftPackets::createPacket<PlayerActionPacket>();
  sp->mPos = pos;
  sp->mResultPos = pos;
  sp->mFace = face;
  sp->mAction = static_cast<PlayerActionType>(0);
  sp->mRuntimeId = player->getRuntimeID();
  sp->mtIsFromServerPlayerMovementSystem = false;
  sender->sendToServer(sp.get());

  // 5) StopDestroyBlock
  auto st = MinecraftPackets::createPacket<PlayerActionPacket>();
  st->mPos = pos;
  st->mResultPos = pos;
  st->mFace = face;
  st->mAction = PlayerActionType::StopDestroyBlock;
  st->mRuntimeId = player->getRuntimeID();
  st->mtIsFromServerPlayerMovementSystem = false;
  sender->sendToServer(st.get());

  // 6) Destroy transaction
  auto tp = MinecraftPackets::createPacket<InventoryTransactionPacket>();
  auto cit = std::make_unique<ItemUseInventoryTransaction>();
  cit->mActionType = ItemUseInventoryTransaction::ActionType::Destroy;
  cit->mSlot = bestTool;
  cit->mItemInHand = NetworkItemStackDescriptor(*container->getItem(bestTool));
  cit->mBlockPos = pos;
  cit->mFace = face;
  cit->mTargetBlockRuntimeId = 0;
  cit->mPlayerPos = mp;
  cit->mClickPos = glm::vec3(0.5f, 1.0f, 0.5f);
  tp->mTransaction = std::move(cit);
  sender->sendToServer(tp.get());

  // 7) Restore slot
  if (bestTool != oldSlot) {
    auto r = PacketUtils::createMobEquipmentPacket(oldSlot);
    sender->sendToServer(r.get());
  }

  // 7.5) Auto Drop: мусор выкидываем сейчас — сервер видит нас у руды, вещи
  // упадут там, а не под ноги (иначе автоподбор поднял бы их обратно).
  dropJunkHere(container);

  // 8) TP back — только если Follow ВЫКЛЮЧЕН
  if (!mFollow.mValue) {
    straightLineTP(mp, pp, false);
  } else {
    player->setPosition(mp);
    auto sv = player->getStateVectorComponent();
    if (sv) sv->mVelocity = glm::vec3(0.f);
  }

  // 9) Clear locally
  TRY_CALL([&]() { BlockUtils::clearBlock(pos); });

  mBlocksMined++;
  mLastBusyAt = NOW;
  mLastMinedAt = mLastBusyAt;
  mCurrentTarget = pos;
  // Сломано, но дроп ещё не подтверждён — если окажется, что сервер в это
  // время блоки не ломал, вернём на перепроверку (trackNoDropStreak).
  if (mSinceLastDrop.size() > 1024)
    mSinceLastDrop.erase(mSinceLastDrop.begin(), mSinceLastDrop.begin() + 512);
  mSinceLastDrop.push_back(pos);
  return true;
}

// =============================================================
// AUTO RELOCATE — всё вокруг выкопано -> прыгаем на новое место
// =============================================================
//
// Руками это было так: модуль всё выкопал -> выключить его -> 2-3 раза
// ".tp 10000 ~ 10000" с паузой ~0.6 с -> включить. Сервер пускает телепорт
// только до края чанков, прогруженных у него вокруг игрока, поэтому первый
// прыжок длинный, а следующие сразу за ним короче — чанки впереди ещё не
// прогрузились. Здесь то же самое, но само. Когда переезжать:
//   A. копать нечего (ближе 60 блоков руды нет — выкопано или фейки, а что
//      дальше, не достать) Idle Time секунд с последнего сломанного блока
//      или дропа. Решение — только после полного прохода сканера по новому
//      месту, но таймер идёт и во время прохода (считается от последней
//      работы, а не от конца скана);
//   B. в инвентарь перестало падать что-либо (kNoDropStreak проверок подряд
//      без дропа) — сразу, без Idle Time.
// Переезд: «Hops» прыжков по kHopDistance на +X +Z (упёрлись — следующий
// переезд повернёт на 90°) с паузой «Hop Delay», той же цепочкой
// телепорт-пакетов, что и .tp; сколько сервер реально пустил, меряется после
// каждого прыжка; потом ждём чанки вокруг нового места (до 5 с) и сканируем.
// Пока идёт переезд, Silent Accept не глотает откаты сервера, иначе клиент
// останется там, куда сервер его не пустил. Уже сломанное (mMinedPositions) и
// память шаблонов не забываются — не то что при выключении модуля руками.

int OreMinerV2::hopCount() const {
  return static_cast<int>(std::clamp(mHopCount.mValue, 1.f, 10.f) + 0.5f);
}

uint64_t OreMinerV2::hopDelayMs() const {
  return static_cast<uint64_t>(std::clamp(mHopDelay.mValue, 100.f, 3000.f) +
                               0.5f);
}

glm::vec3 OreMinerV2::hopDirection() const {
  glm::vec3 dir(1.f, 0.f, 1.f); // как ".tp 10000 ~ 10000": +X +Z
  // Прыжки упирались в стену (граница мира, сервер не пускает) — каждый раз
  // поворачиваем на 90° по часовой (вид сверху: +X -> +Z -> -X -> -Z).
  for (int i = 0; i < (mHopTurn & 3); i++)
    dir = glm::vec3(-dir.z, 0.f, dir.x);
  return glm::normalize(dir);
}

// Клиент получил чанки вокруг: в каждом из (2r+1)^2 чанков есть данные
// подчанка, в котором стоит игрок (то же, что читает сканер).
bool OreMinerV2::chunksReadyAround(const glm::vec3 &pos, int radius) {
  auto bs = ClientInstance::get()->getBlockSource();
  if (!bs)
    return false;
  // floor, а не ChunkPos(vec3): тот режет к нулю и на минусовых координатах
  // ошибается на чанк.
  const ChunkPos c(static_cast<int>(std::floor(pos.x)) >> 4,
                   static_cast<int>(std::floor(pos.z)) >> 4);
  const int sub =
      (static_cast<int>(std::floor(pos.y)) - bs->getBuildDepth()) >> 4;
  bool ready = true;
  const bool ok = TRY_CALL([&]() {
    for (int dx = -radius; dx <= radius && ready; dx++) {
      for (int dz = -radius; dz <= radius && ready; dz++) {
        LevelChunk *ch = bs->getChunk(ChunkPos(c.x + dx, c.y + dz));
        auto *subs = ch ? ch->getSubChunks() : nullptr;
        if (!subs || sub < 0 || sub >= static_cast<int>(subs->size()) ||
            !(*subs)[sub].blockReadPtr)
          ready = false;
      }
    }
  });
  return ok && ready;
}

// Вызывается из Idle, когда копать нечего (findNearestCluster пуст).
void OreMinerV2::maybeAutoRelocate(Actor *player, uint64_t now) {
  if (!mAutoRelocate.mValue)
    return;
  // Идёт пауза/спуск после смены координат или ждём телепорт от /rtp —
  // переезд подождёт: иначе он утащит игрока с места, куда его только что
  // перекинул сервер (или ещё не перекинул).
  if (OreMinerV2Impl::hiddenRecovering() ||
      OreMinerV2Impl::hiddenRtpPending(now))
    return;
  // Сканер ещё не прошёл всё вокруг — руда, может, просто не найдена пока.
  // Таймер при этом не сбрасываем: Idle Time считается от последней работы.
  if (!mScanComplete)
    return;
  const auto idleMs = static_cast<uint64_t>(
      std::clamp(mIdleTime.mValue, 0.f, 10.f) * 1000.f + 0.5f);
  const uint64_t idle = OreMinerV2Impl::since(now, mLastBusyAt);
  if (idle < idleMs)
    return;
  if (stopIfEmptyRelocations(*this))
    return;
  std::string why =
      fmt::format("нечего копать {:.1f} с", static_cast<double>(idle) / 1000.0);
  if (mOutOfReach > 0)
    why += fmt::format(", дальше {} бл. ещё {}", static_cast<int>(mineReach()),
                       mOutOfReach);
  startRelocation(player, std::move(why), now);
}

void OreMinerV2::startRelocation(Actor *player, std::string why,
                                 uint64_t now) {
  if (OreMinerV2Impl::hiddenRecovering() ||
      OreMinerV2Impl::hiddenRtpPending(now))
    return;
  mRelocateNow.clear();
  abortCheck(); // сюда приходят уже без ожидающей проверки — на всякий случай

  // Переезды подряд, после которых ничего не упало (стоп-кран). Считаются
  // дропы, а не сломанные блоки: блоки «ломаются» и тогда, когда сервер их
  // не ломает. Место, где модуль включили, — не результат переезда.
  if (mRelocations > 0)
    mEmptyRelocations = mDropsSinceHop == 0 ? mEmptyRelocations + 1 : 0;
  mDropsSinceHop = 0;

  mState = MineState::Idle;
  mCurrentCluster.clear();
  mCurrentClusterIdx = 0;
  mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
  mTickDelay = 0;
  // Серия «без дропа» и пауза относятся к старому месту.
  mPauseUntil = 0;
  mNoDropStreak = mStreakLevel = 0;
  mSinceLastDrop.clear();
  // Найденное вокруг старого места больше не нужно (сломанное помним в
  // mMinedPositions, шаблоны — в mChunkSpots).
  resetScan();

  mHopPhase = HopPhase::Hopping;
  mRelocating.store(true);
  mHopCorrections.store(0);
  mHopReason = std::move(why);
  mHopsDone = 0;
  mHopNextAt = now; // первый прыжок — сразу
  mHopStartedAt = now;
  mSettleSince = 0;
  mHopOrigin = *player->getPos();
  mHopFrom = mHopOrigin;
  mHopDir = hopDirection();
  mHopMoves.clear();
  mRelocations++;

  // Куда летим — по сторонам света (для Look и после поворотов тоже).
  std::string where;
  if (mHopDir.x > 0.38f)
    where = "+X";
  else if (mHopDir.x < -0.38f)
    where = "-X";
  if (mHopDir.z > 0.38f)
    where += where.empty() ? "+Z" : " +Z";
  else if (mHopDir.z < -0.38f)
    where += where.empty() ? "-Z" : " -Z";
  if (mHopTurn % 4 != 0)
    where += " (повернул)";
  spdlog::info("[OreMinerV2] relocate #{} ({}): {} hops x {} blocks, dir {}",
               mRelocations, mHopReason, hopCount(),
               static_cast<int>(kHopDistance), where);
  ChatUtils::displayClientMessage(fmt::format(
      "§7[OreMinerV2] §bПереезд§7 ({}): {} x {} бл. на §f{}", mHopReason,
      hopCount(), static_cast<int>(kHopDistance), where));

  tickRelocation(player, now); // первый прыжок — сразу, в этом же тике
}

void OreMinerV2::tickRelocation(Actor *player, uint64_t now) {
  const glm::vec3 pos = *player->getPos();

  if (mHopPhase == HopPhase::Hopping) {
    if (now < mHopNextAt)
      return; // пауза между прыжками: сервер догружает чанки, откат доходит

    bool stuck = false;
    if (mHopsDone > 0) {
      // Где мы на самом деле — после возможного отката сервера.
      const float moved =
          glm::length(glm::vec2(pos.x - mHopFrom.x, pos.z - mHopFrom.z));
      mHopMoves.push_back(static_cast<int>(std::lround(moved)));
      stuck = moved < 4.f; // не пустил вовсе — дальше биться бесполезно
    }
    if (mHopsDone >= hopCount() || stuck) {
      mHopPhase = HopPhase::Settling;
      mSettleSince = now;
      return;
    }

    // Прыжок — как .tp: цепочка телепорт-пакетов по Step Distance + сам
    // клиент туда же. Не пустит сервер — вернёт откатом (его не глотаем).
    const glm::vec3 to = pos + mHopDir * kHopDistance;
    straightLineTP(pos, to, true);
    player->setPosition(to);
    if (auto sv = player->getStateVectorComponent())
      sv->mVelocity = glm::vec3(0.f);
    mHopFrom = pos;
    mHopsDone++;
    mHopNextAt = now + hopDelayMs();
    // Свой прыжок: сторож координат не должен принять его за «сервер кинул».
    OreMinerV2Impl::hiddenOwnHop(to);
    if (mDebug.mValue)
      ChatUtils::displayClientMessage(fmt::format(
          "§7[OreMinerV2] §bпрыжок§7 на {:.0f} бл. ({}/{})", kHopDistance,
          mHopsDone, hopCount()));
    return;
  }

  // Settling. Минимум полсекунды: запоздавший откат сервера должен успеть
  // прийти, пока Silent Accept выключен. Дальше — пока не придут чанки
  // вокруг (радиус 2: столько соседей нужно Pattern Filter), но не дольше
  // kSettleMaxMs.
  if (now - mSettleSince < 500)
    return;
  const bool ready = chunksReadyAround(pos, 2);
  if (!ready && now - mSettleSince < kSettleMaxMs)
    return;
  finishRelocation(player, ready, now);
}

void OreMinerV2::finishRelocation(Actor *player, bool chunksReady,
                                  uint64_t now) {
  const glm::vec3 pos = *player->getPos();
  const int total = static_cast<int>(std::lround(
      glm::length(glm::vec2(pos.x - mHopOrigin.x, pos.z - mHopOrigin.z))));
  std::string parts;
  for (size_t i = 0; i < mHopMoves.size(); i++) {
    if (i)
      parts += '+';
    parts += std::to_string(mHopMoves[i]);
  }
  if (parts.empty())
    parts = "0";
  const int corrections = mHopCorrections.load();
  const double secs = static_cast<double>(now - mHopStartedAt) / 1000.0;

  mHopPhase = HopPhase::None;
  mRelocating.store(false);
  mHopsDone = 0;
  resetScan();       // центр спирали — здесь, mScanComplete = false
  mLastBusyAt = now; // Idle Time — заново, от прибытия
  OreMinerV2Impl::hiddenQuiet(now + OreMinerV2Impl::kQuietMs); // поздний откат сервера — не «скачок»

  // Сдвинулись меньше чем на чанк — дальше в эту сторону не пускают.
  const bool blocked = total < 16;
  if (blocked)
    mHopTurn++;

  spdlog::info("[OreMinerV2] relocated {} blocks ({}) in {:.1f} s, {} server "
               "corrections{}{}",
               total, parts, secs, corrections,
               chunksReady ? "" : ", chunks not ready",
               blocked ? ", blocked -> turning 90 deg" : "");
  std::string msg = fmt::format(
      "§7[OreMinerV2] §bПереехал§7 на §f{}§7 бл. ({}) за {:.1f} с", total,
      parts, secs);
  if (corrections > 0)
    msg += fmt::format(", сервер поправил позицию {} р.", corrections);
  if (!chunksReady)
    msg += ", §eчанки ещё грузятся§7";
  if (blocked)
    msg += ". §eДальше не пускает§7 — в следующий раз поверну на 90°";
  ChatUtils::displayClientMessage(msg);

  if (mDebug.mValue && debugOpenFile()) {
    mDbgFile << "# " << clockString() << " переезд (" << mHopReason << "): "
             << static_cast<int>(std::floor(mHopOrigin.x)) << ' '
             << static_cast<int>(std::floor(mHopOrigin.y)) << ' '
             << static_cast<int>(std::floor(mHopOrigin.z)) << " -> "
             << static_cast<int>(std::floor(pos.x)) << ' '
             << static_cast<int>(std::floor(pos.y)) << ' '
             << static_cast<int>(std::floor(pos.z)) << " = " << total
             << " бл. (" << parts << ")";
    if (corrections > 0)
      mDbgFile << ", откатов " << corrections;
    if (!chunksReady)
      mDbgFile << ", чанки не догрузились";
    mDbgFile << '\n';
    mDbgFile.flush();
  }
}

void OreMinerV2::cancelRelocation() {
  mHopPhase = HopPhase::None;
  mRelocating.store(false);
  mRelocateNow.clear();
  mHopsDone = 0;
  mHopMoves.clear();
}

// =============================================================
// MAIN TICK — scan chunks + mining state machine
// =============================================================

void OreMinerV2::onBaseTickEvent(BaseTickEvent &event) {
  std::lock_guard<std::recursive_mutex> lk(mMutex);

  auto player = event.mActor;
  if (!player) return;

  syncDebugSession();

  if (!ClientInstance::get()->getLevelRenderer()) {
    abortCheck();
    cancelRelocation();
    resetScan();
    mState = MineState::Idle;
    mCurrentCluster.clear();
    return;
  }

  auto source = ClientInstance::get()->getBlockSource();
  if (!source) return;
  syncSpotsWorld();

  const uint64_t now = static_cast<uint64_t>(NOW);

  // =================== HIDDEN ===================
  // /heal раз в 5 минут и сторож координат (скачок -> /rtp -> вниз на y=10).
  // Пока сторож чинит позицию, ничего не сканируем и не копаем.
  if (OreMinerV2Impl::hiddenTick(*this, player, now))
    return;

  // Auto Drop: что принесла копка (вещи выкидываются в mineBlockAtPos).
  learnJunk(now);

  // =================== RELOCATION ===================
  // Пока переезжаем, не сканируем и не копаем: чанки вокруг меняются, а всё
  // найденное раньше осталось позади.
  if (mHopPhase != HopPhase::None) {
    tickRelocation(player, now);
    return;
  }

  // =================== SCANNING ===================
  // Спираль по чанкам вокруг игрока. Читаются только подчанки, где может быть
  // руда в пределах досягаемости: чанк ближней точкой не дальше scanReach()
  // по горизонтали и подчанк в пределах y ± mineReach(). Остальное
  // пропускается, не тратя бюджет тика, поэтому полный проход — пара секунд.
  {
    const glm::vec3 pp = *player->getPos();
    const int depth = source->getBuildDepth();
    const int numSub = (source->getBuildHeight() - depth) / 16;
    const int subLo = (std::max)(
        0, static_cast<int>(std::floor((pp.y - mineReach() - depth) / 16.f)));
    const int subHi = (std::min)(
        numSub - 1,
        static_cast<int>(std::floor((pp.y + mineReach() - depth) / 16.f)));
    int budget = kScanPerTick;
    for (int guard = 0; budget > 0 && guard < 4096; guard++) {
      const int ring =
          (std::max)(std::abs(mCurrentChunkPos.x - mSearchCenter.x),
                     std::abs(mCurrentChunkPos.y - mSearchCenter.y));
      if (ring > scanRings()) {
        // Проход закончен. Первым полным считается тот, в котором у клиента
        // были все чанки в пределах досягаемости (или какие-то так и не
        // пришли за kScanGiveUpMs — тогда хватит и того, что есть).
        if (!mScanComplete &&
            (mPassMissing == 0 || OreMinerV2Impl::since(now, mScanStartedAt) >= kScanGiveUpMs))
          mScanComplete = true;
        mPassMissing = 0;
        if (mScanDirty) {
          mScanDirty = false; // до вызова: updateClusters может вернуть true
          updateClusters();
          mLastClusterUpdate = now;
        }
        mSearchCenter = OreMinerV2Impl::chunkOf(pp);
        mCurrentChunkPos = mSearchCenter;
        mStepsCount = 0;
        mSteps = 1;
        mDirectionIndex = 0;
        mSubChunkIndex = 0;
        break;
      }
      const float cx0 = mCurrentChunkPos.x * 16.f, cz0 = mCurrentChunkPos.y * 16.f;
      const float hx = pp.x - std::clamp(pp.x, cx0, cx0 + 16.f);
      const float hz = pp.z - std::clamp(pp.z, cz0, cz0 + 16.f);
      const float h2 = hx * hx + hz * hz;
      if (h2 > scanReach() * scanReach() || subLo > subHi ||
          mSubChunkIndex > subHi) {
        mSubChunkIndex = numSub - 1; // весь чанк (или его остаток) — мимо
        moveToNext();
        continue;
      }
      if (mSubChunkIndex <= subLo) {
        // Первый подчанк окна: есть ли у клиента этот чанк вообще.
        mSubChunkIndex = subLo;
        LevelChunk *ch = nullptr;
        TRY_CALL([&]() { ch = source->getChunk(mCurrentChunkPos); });
        if (!ch) {
          if (h2 <= mineReach() * mineReach())
            mPassMissing++;
          mSubChunkIndex = numSub - 1;
          moveToNext();
          continue;
        }
      }
      bool ok = false;
      tryProcessSub(ok, mCurrentChunkPos, mSubChunkIndex);
      if (ok)
        budget--;
      moveToNext();
    }

    BlockPos bp = *player->getPos();
    int sc = (bp.y - depth) >> 4;
    bool r = false;
    tryProcessSub(r, OreMinerV2Impl::chunkOf(pp), sc);

    if (mScanDirty && now - mLastClusterUpdate > 2000) {
      mScanDirty = false; // до вызова: updateClusters может вернуть true
      updateClusters();
      mLastClusterUpdate = now;
    }
  }

  // =================== MINING ===================
  // Сломанный блок ждёт свой дроп. Ожидание идёт каждый тик параллельно с
  // задержкой Speed, но следующий блок не ломается, пока нет вердикта, —
  // иначе дроп нельзя привязать к координате.
  if (mPending.active && !pollCheck()) {
    if (mTickDelay > 0)
      mTickDelay--;
    return;
  }

  // В инвентарь ничего не падает (см. trackNoDropStreak) — переезжаем сразу.
  if (!mRelocateNow.empty()) {
    std::string why = std::move(mRelocateNow);
    mRelocateNow.clear();
    startRelocation(player, std::move(why), now);
    return;
  }

  // Bot-цикл одного блока (gm → ямка → человеческая копка → gm). Стоит
  // после pollCheck: пока ждём дроп, botTick не зовётся — возврат в креатив
  // случится только после вердикта проверки.
  if (mBotPhase != BotPhase::None) {
    botTick(player, now);
    return;
  }

  if (mTickDelay > 0) {
    mTickDelay--;
    return;
  }

  // Пауза после серии «без дропа» (см. trackNoDropStreak): сканер работает,
  // проверки дожидаются, но новые блоки не ломаем.
  if (now < mPauseUntil) {
    mLastBusyAt = now; // пауза — не «нечего копать»
    return;
  }

  glm::vec3 playerPos = *player->getPos();

  switch (mState) {
  // ----- IDLE -----
  case MineState::Idle: {
    auto cluster = findNearestCluster(playerPos, mMinedPositions);
    if (cluster.empty()) {
      maybeAutoRelocate(player, now); // всё вокруг выкопано?
      return;
    }

    mCurrentCluster = cluster;
    mCurrentClusterIdx = 0;

    // Запоминаем тип руды кластера по первому блоку
    auto it = mFilteredBlocks.find(mCurrentCluster[0]);
    mCurrentClusterOreId = (it != mFilteredBlocks.end())
        ? it->second.block->mLegacy->getBlockId() : 0;

    const BlockPos fp = mCurrentCluster[0];
    Block *fb = source->getBlock(fp);
    if (!fb || fb->mLegacy->isAir()) {
      mMinedPositions.insert(fp);
      mCurrentCluster.clear();
      return;
    }

    const int seenId = fb->mLegacy->getBlockId();
    InvSnapshot before = getInventorySnapshot();

    // Bot: НЕ ломаем сразу. Захватываем цель, дальше цикл ведёт botTick
    // (креатив → ямка → gm в выживание → человеческая копка → gm обратно).
    // Снимок инвентаря для проверки дропа уже сделан — botFinishMined
    // передаст его в startCheck, как обычная копка.
    if (mBot.mValue) {
      mClusterNo++;
      mClusterReal = mClusterFake = mClusterNoDrop = 0;
      if (!botBeginTarget(fp, seenId, true, player, std::move(before))) {
        mMinedPositions.insert(fp);
        mCurrentCluster.clear();
        mCurrentClusterIdx = 0;
        return;
      }
      mState = MineState::Mining;
      mTickDelay = 1;
      break;
    }

    if (!mineBlockAtPos(fp, player)) {
      mMinedPositions.insert(fp);
      mCurrentCluster.clear();
      return;
    }
    mMinedPositions.insert(fp);
    mCurrentClusterIdx = 1;

    // Новый кластер: свой номер в дампе и свои счётчики.
    mClusterNo++;
    mClusterReal = mClusterFake = mClusterNoDrop = 0;

    // Первый блок решает судьбу всего кластера — его проверяем всегда.
    startCheck(fp, seenId, true, std::move(before));

    mState = MineState::Mining;
    mTickDelay = 1;
    if (std::exchange(mDropSettle, false))
      mTickDelay = (std::max)(mTickDelay, kDropSettleTicks);
    break;
  }

  // ----- MINING -----
  case MineState::Mining: {
    // Сюда попадаем только с готовым вердиктом: фейковый первый блок уже
    // перевёл модуль в Idle внутри finishCheck().

    // Mine next block in cluster (strict order, no skipping)
    if (mCurrentClusterIdx >= static_cast<int>(mCurrentCluster.size())) {
      spdlog::info("[OreMinerV2] Cluster done! Mined: {}, Fakes: {}",
                   mBlocksMined, mFakeClusters);
      if (mDebug.mValue)
        ChatUtils::displayClientMessage(fmt::format(
            "§7[OreMinerV2] §fКластер §e#{}§f {} ({} бл.): §a{} real§7, §c{} "
            "fake§7, §e{} nodrop",
            mClusterNo, oreTypeName(mCurrentClusterOreId),
            mCurrentCluster.size(), mClusterReal, mClusterFake,
            mClusterNoDrop));
      mCurrentCluster.clear();
      mCurrentClusterIdx = 0;
      mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
      mState = MineState::Idle;
      mTickDelay = 2;
      return;
    }

    // Копия, а не ссылка: VeinMiner ниже дописывает в mCurrentCluster.
    const BlockPos p = mCurrentCluster[mCurrentClusterIdx];

    // Bot: следующий блок кластера — тоже humane-циклом через botTick, а не
    // инста-пакетом. (VeinMiner в bot-режиме не расширяет кластер: ямка
    // копается в креативе, руды вокруг цели не трогаются — расширять нечего.)
    // Регистрируем проверку дропа всегда, как первый блок: без неё после
    // копки в выживании мы бы сразу ушли в креатив и потеряли бы дроп.
    if (mBot.mValue && !mMinedPositions.contains(p)) {
      Block *b = source->getBlock(p);
      const int seenId = (b && b->mLegacy) ? b->mLegacy->getBlockId() : 0;
      InvSnapshot before = getInventorySnapshot();
      if (!botBeginTarget(p, seenId, false, player, std::move(before))) {
        mMinedPositions.insert(p);
        mCurrentClusterIdx++;
        mTickDelay = static_cast<int>(mSpeed.mValue);
        break;
      }
      break; // botTick дальше ведёт сам; индекс сдвинет botFinishMined
    }

    if (!mMinedPositions.contains(p)) {
      // С Debug по дропу проверяется каждый блок. Без Debug — ещё и
      // последний блок кластера: дроп приходит по порядку, так что, дождавшись
      // его, мы знаем, что в пути не осталось ничего от этого кластера, и
      // запоздавший алмаз/булыжник не попадёт в проверку следующего.
      const bool lastInCluster =
          mCurrentClusterIdx + 1 == static_cast<int>(mCurrentCluster.size());
      const bool verify = mDebug.mValue || lastInCluster;
      Block *b = source->getBlock(p);
      const int seenId = (b && b->mLegacy) ? b->mLegacy->getBlockId() : 0;
      InvSnapshot before;
      if (verify)
        before = getInventorySnapshot();
      if (mineBlockAtPos(p, player) && verify)
        startCheck(p, seenId, false, std::move(before));
    }
    mMinedPositions.insert(p); // помечаем в любом случае, чтобы не застрять
    mCurrentClusterIdx++;
    mTickDelay = static_cast<int>(mSpeed.mValue);
    if (std::exchange(mDropSettle, false))
      mTickDelay = (std::max)(mTickDelay, kDropSettleTicks);

    // VeinMiner: after mining, BFS from this pos to find more same-type ore
    if (mVeinMiner.mValue) {
      auto cluster = getCluster(p, mFoundBlocks);
      for (auto &cp : cluster) {
        if (mMinedPositions.contains(cp)) continue;
        if (mPatternBlocks.contains(cp)) continue;
        bool already = false;
        for (auto &ep : mCurrentCluster) {
          if (ep == cp) { already = true; break; }
        }
        if (!already) mCurrentCluster.push_back(cp);
      }
    }
    break;
  }
  }
}

// =============================================================
// PACKET OUT — capture rotations
// =============================================================

void OreMinerV2::onPacketOutEvent(PacketOutEvent &event) {
  if (event.mPacket->getId() == PacketID::MovePlayer) {
    auto pkt = event.getPacket<MovePlayerPacket>();
    mRots = {pkt->mRot.x, pkt->mRot.y, pkt->mYHeadRot};
  }
  // Bot: пока ломаем по-человечески, каждый PlayerAuthInput смотрит точно на
  // цель (как держит мышь обычный игрок) — сервер видит честные ротации.
  if (event.mPacket->getId() == PacketID::PlayerAuthInput && mBotShouldRotate &&
      mBotPhase == BotPhase::HumanMining && mBotTarget.x != INT_MAX) {
    auto player = ClientInstance::get()->getLocalPlayer();
    if (player && player->getPos()) {
      auto paip = event.getPacket<PlayerAuthInputPacket>();
      if (paip) {
        const glm::vec3 eye = *player->getPos() + glm::vec3(0.f, 1.62f, 0.f);
        const AABB box(mBotTarget, glm::vec3(1.f, 1.f, 1.f));
        const glm::vec2 rots = MathUtils::getRots(eye, box);
        paip->mRot = rots;
        paip->mYHeadRot = rots.y;
      }
    }
  }
  // Ушёл /rtp (наш или набранный руками): следующий скачок позиции — его
  // телепорт, сторож сразу спустится на y=10, а не пошлёт второй /rtp.
  if (event.mPacket->getId() == PacketID::CommandRequest) {
    auto pkt = event.getPacket<CommandRequestPacket>();
    const std::string c = toLowerAscii(pkt->mCommand);
    for (const char *k : {"/rtp", "/wild", "/randomtp"})
      if (c.rfind(k, 0) == 0)
        OreMinerV2Impl::hiddenRtpSent(static_cast<uint64_t>(NOW));
  }
}

// =============================================================
// PACKET IN — silent accept + dimension/respawn reset
// =============================================================

void OreMinerV2::onPacketInEvent(PacketInEvent &event) {
  if (event.mPacket->getId() == PacketID::MovePlayer) {
    auto player = ClientInstance::get()->getLocalPlayer();
    if (!player)
      return;
    auto pkt = event.getPacket<MovePlayerPacket>();
    if (pkt->mPlayerID != player->getRuntimeID())
      return;
    if (mRelocating.load()) {
      // Переезд: сервер пустил только до края прогруженных чанков и вернул
      // туда. Пропускаем как есть — клиент должен встать туда же, где нас
      // видит сервер (Silent Accept тут оставил бы клиента «впереди»).
      // Откатом считаем, только если ставят не туда, где мы уже стоим
      // (некоторые серверы просто подтверждают телепорт).
      if (glm::distance(pkt->mPos, *player->getPos()) > 2.f)
        mHopCorrections.fetch_add(1);
    } else if (mSilentAccept.mValue &&
               glm::distance(pkt->mPos, *player->getPos()) <= OreMinerV2Impl::kJumpDist) {
      event.cancel();
      ClientInstance::get()->getPacketSender()->sendToServer(pkt.get());
    }
    // Дальше 100 блоков — не откат нашей цепочки (та не дальше 60), а сервер
    // сам переставил игрока (спавн, /rtp, смерть): пускаем как есть, клиент
    // должен оказаться там же, а сторож координат разберётся, что делать.
  }

  if (event.mPacket->getId() == PacketID::ChangeDimension) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    abortCheck();
    cancelRelocation();
    mState = MineState::Idle;
    mCurrentCluster.clear();
    mCurrentClusterIdx = 0;
    mMinedPositions.clear();
    mPacketPositions.clear();
    mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
    mChunkSpots.clear(); // другое измерение — шаблоны оттуда не годятся
    resetScan();
  }

  if (event.mPacket->getId() == PacketID::PlayerAction) {
    auto pkt = event.getPacket<PlayerActionPacket>();
    if (pkt->mAction == PlayerActionType::Respawn) {
      std::lock_guard<std::recursive_mutex> lk(mMutex);
      abortCheck();
      cancelRelocation();
      mState = MineState::Idle;
      mCurrentCluster.clear();
      mCurrentClusterIdx = 0;
      mMinedPositions.clear();
      mCurrentTarget = {INT_MAX, INT_MAX, INT_MAX};
      resetScan();
    }
  }
}

// =============================================================
// RENDER
// =============================================================

void OreMinerV2::onRenderEvent(RenderEvent &event) {
  auto player = ClientInstance::get()->getLocalPlayer();
  if (!player)
    return;

  std::lock_guard<std::recursive_mutex> lk(mMutex);

  auto drawList = ImGui::GetBackgroundDrawList();

  float alpha = 1.0f;
  uint64_t fadeTime = 500;
  uint64_t now = NOW;

  if (mLastPathTime + fadeTime < now)
    mPacketPositions.clear();
  else {
    alpha = 1.f - static_cast<float>(now - mLastPathTime) /
                      static_cast<float>(fadeTime);
    alpha = std::clamp(alpha, 0.f, 1.f);
  }

  // ---------- BLOCK ESP + DUMP SEEN ----------
  // Сессию Debug (старт/стоп файлов) ведёт syncDebugSession — её зовёт и тик.
  // Проверенные блоки (real/fake) пишет тик, здесь — только «сырой» дамп
  // Dump Seen: тем же проходом, что и рендер, дампятся ровно те блоки, которые
  // модуль считает найденными (радиус + тип руды), включая те, что сейчас за
  // спиной/за кадром. Каждая координата пишется один раз. Фейки тут тоже
  // есть — это то, что модуль ВИДИТ, а не то, что реально оказалось рудой.
  syncDebugSession();

  const bool wantEsp = mDrawBlocks.mValue;
  const bool wantDump = mDebug.mValue && mDumpSeen.mValue;

  if (wantEsp || wantDump) {
    glm::ivec3 pp = *player->getPos();
    const float radSq = mineReach() * mineReach(); // что модуль будет копать

    std::vector<DebugRow> dumpRows;
    int rendered = 0;

    for (auto &[pos, fb] : mFilteredBlocks) {
      if (!fb.block || !fb.block->mLegacy)
        continue;

      const int blockId = fb.block->mLegacy->getBlockId();
      if (!isEnabledOre(blockId))
        continue;

      glm::vec3 d = glm::vec3(pos) - glm::vec3(pp);
      if (d.x * d.x + d.y * d.y + d.z * d.z > radSq)
        continue;

      // За кадром боксы не рисуем: с углём их тысячи, и каждый лишний
      // AddPolyline/AddConvexPolyFilled — это просадка FPS.
      ImVec2 cs;
      bool onScreen = false;
      if (wantEsp || wantDump)
        onScreen =
            RenderUtils::worldToScreen(glm::vec3(pos) + glm::vec3(0.5f), cs);

      // И не больше 250 боксов за кадр.
      if (wantEsp && onScreen && rendered < 250) {
        auto pts = MathUtils::getImBoxPoints(fb.aabb);
        if (!pts.empty()) {
          drawList->AddPolyline(pts.data(), pts.size(), fb.color, 0, 2.0f);
          drawList->AddConvexPolyFilled(
              pts.data(), pts.size(),
              ImColor(fb.color.Value.x, fb.color.Value.y, fb.color.Value.z,
                      0.15f));
          rendered++;
        }
      }

      if (wantDump && mDebugWritten.insert(pos).second) {
        DebugRow row;
        row.pos = pos;
        row.blockId = blockId;
        row.distance = glm::length(d);
        row.onScreen = onScreen;
        row.screenX = onScreen ? cs.x : 0.f;
        row.screenY = onScreen ? cs.y : 0.f;
        dumpRows.push_back(row);
      }
    }

    if (wantDump)
      debugFlush(dumpRows);
  }

  // ---------- TP PATH ----------
  if (mDrawPath.mValue && !mPacketPositions.empty()) {
    std::vector<ImVec2> pts;
    for (auto &p : mPacketPositions) {
      ImVec2 s;
      if (RenderUtils::worldToScreen(p, s))
        pts.push_back(s);
    }
    for (size_t i = 0; i + 1 < pts.size(); i++) {
      ImColor c = ColorUtils::getThemedColor(static_cast<float>(i) * 0.05f);
      c.Value.w *= alpha;
      drawList->AddLine(pts[i], pts[i + 1], c, 2.0f);
    }
  }

  // ---------- CURRENT TARGET ----------
  // В Bot-режиме реально ломается mBotTarget, а mCurrentTarget обновляется
  // только после копки — бокс обязан сидеть на mBotTarget, иначе он висит
  // на предыдущем блоке и врёт, где сейчас ломается.
  BlockPos displayTarget = mCurrentTarget;
  if (mBotPhase != BotPhase::None && mBotTarget.x != INT_MAX)
    displayTarget = mBotTarget;
  if (mDrawTarget.mValue && displayTarget.x != INT_MAX &&
      (!mCurrentCluster.empty() || mBotPhase != BotPhase::None)) {
    AABB box;
    box.mMin = glm::vec3(displayTarget);
    box.mMax = glm::vec3(displayTarget) + glm::vec3(1.f);
    auto pts = MathUtils::getImBoxPoints(box);
    if (!pts.empty()) {
      drawList->AddConvexPolyFilled(
          pts.data(), pts.size(),
          ImColor(0, 255, 0, static_cast<int>(40 * alpha)));
      drawList->AddPolyline(pts.data(), pts.size(),
                            ImColor(0, 255, 0, static_cast<int>(200 * alpha)),
                            true, 2.f);
    }

    ImVec2 ps, ts;
    glm::vec3 center = glm::vec3(displayTarget) + glm::vec3(0.5f);
    if (RenderUtils::worldToScreen(*player->getPos(), ps) &&
        RenderUtils::worldToScreen(center, ts)) {
      ImColor lc = ColorUtils::getThemedColor(0);
      lc.Value.w = 0.4f * alpha;
      drawList->AddLine(ps, ts, lc, 1.5f);
    }
  }

  // ---------- REMAINING CLUSTER ----------
  if (mDrawCluster.mValue && !mCurrentCluster.empty() &&
      mState != MineState::Idle) {
    // Жёлтый — ждём дроп первого блока (решается, фейк ли кластер).
    const bool checkingCluster = mPending.active && mPending.decides;
    ImColor cc = checkingCluster
                     ? ImColor(255, 255, 0, static_cast<int>(60 * alpha))
                     : ImColor(0, 200, 255, static_cast<int>(60 * alpha));

    for (size_t i = mCurrentClusterIdx; i < mCurrentCluster.size(); i++) {
      AABB box;
      box.mMin = glm::vec3(mCurrentCluster[i]);
      box.mMax = glm::vec3(mCurrentCluster[i]) + glm::vec3(1.f);
      auto pts = MathUtils::getImBoxPoints(box);
      if (!pts.empty())
        drawList->AddConvexPolyFilled(pts.data(), pts.size(), cc);
    }
  }

  // ---------- STATUS TEXT ----------
  {
    ImVec2 ss = ImGui::GetIO().DisplaySize;
    float cx = ss.x * 0.5f;
    float topY = ss.y * 0.05f;
    std::string status;

    const bool paused = now < mPauseUntil;
    const bool recovering = OreMinerV2Impl::hiddenRecovering();
    // Auto Relocate ждёт Idle Time — показываем обратный отсчёт.
    const bool idleWait = mAutoRelocate.mValue && !recovering &&
                          mHopPhase == HopPhase::None &&
                          mState == MineState::Idle && !paused &&
                          !mPending.active;
    if (recovering) {
      status = OreMinerV2Impl::hiddenStatus(now);
    } else if (mHopPhase == HopPhase::Hopping) {
      status = "Relocating: hop " + std::to_string(mHopsDone) + "/" +
               std::to_string(hopCount());
    } else if (mHopPhase == HopPhase::Settling) {
      status = "Relocating: waiting for chunks";
    } else {
      switch (mState) {
      case MineState::Idle: {
        if (mFilteredBlocks.empty() && !paused && !idleWait)
          return;
        const size_t reach =
            mFilteredBlocks.size() > static_cast<size_t>(mOutOfReach)
                ? mFilteredBlocks.size() - static_cast<size_t>(mOutOfReach)
                : 0;
        status = reach == 0 ? std::string("Nothing to mine")
                            : "Scanning... [" + std::to_string(reach) +
                                  " ores]";
        if (mOutOfReach > 0)
          status += " | " + std::to_string(mOutOfReach) + " out of reach (>" +
                    std::to_string(static_cast<int>(mineReach())) + ")";
        if (idleWait && reach == 0) {
          if (!mScanComplete) {
            status += " | scanning area";
          } else {
            const auto idleMs = static_cast<uint64_t>(
                std::clamp(mIdleTime.mValue, 0.f, 10.f) * 1000.f + 0.5f);
            const uint64_t idle = OreMinerV2Impl::since(now, mLastBusyAt);
            const uint64_t left = idle < idleMs ? idleMs - idle : 0;
            char buf[48];
            snprintf(buf, sizeof(buf), " | hop in %.1fs",
                     static_cast<double>(left) / 1000.0);
            status += buf;
          }
        }
        break;
      }
      case MineState::Mining:
        if (mPending.active && mPending.decides)
          status = "Checking...";
        else
          status = "Mining " + std::to_string(mCurrentClusterIdx) + "/" +
                   std::to_string(mCurrentCluster.size()) +
                   " | Fakes: " + std::to_string(mFakeClusters);
        break;
      }
    }

    if (mDebug.mValue) {
      status += " | Real: " + std::to_string(mDbgReal) +
                " Fake: " + std::to_string(mDbgFake);
      if (mDbgNoDrop > 0)
        status += " NoDrop: " + std::to_string(mDbgNoDrop);
      if (mDumpSeen.mValue)
        status += " | Seen: " + std::to_string(mDebugRows);
    }
    if (mPatternFilter.mValue && !mPatternSkipped.empty())
      status += " | Pattern: " + std::to_string(mPatternSkipped.size());
    if (mAutoDrop.mValue && mJunkDropped > 0)
      status += " | Dropped: " + std::to_string(mJunkDropped);
    if (paused)
      status = "Paused: no drops (" +
               std::to_string((mPauseUntil - now + 999) / 1000) + "s) | " +
               status;
    if (mBotPhase != BotPhase::None)
      status = std::string(botPhaseLabel()) + " | " + status;

    ImVec2 ts = ImGui::CalcTextSize(status.c_str());
    drawList->AddRectFilled(ImVec2(cx - ts.x * 0.5f - 5.f, topY - 2.f),
                            ImVec2(cx + ts.x * 0.5f + 5.f, topY + ts.y + 2.f),
                            ImColor(0.f, 0.f, 0.f, 0.5f), 4.f);
    drawList->AddText(ImVec2(cx - ts.x * 0.5f, topY),
                      ImColor(1.f, 1.f, 1.f, alpha), status.c_str());
  }
}

std::string OreMinerV2::getSettingDisplay() {
  if (OreMinerV2Impl::hiddenRecovering())
    return "RTP";
  if (mBotPhase != BotPhase::None)
    return botPhaseLabel();
  if (mHopPhase == HopPhase::Hopping)
    return "Hop " + std::to_string(mHopsDone) + "/" + std::to_string(hopCount());
  if (mHopPhase == HopPhase::Settling)
    return "Hop: chunks";
  std::string s;
  switch (mState) {
  case MineState::Idle:
    s = "Idle";
    break;
  case MineState::Mining:
    s = std::to_string(mCurrentClusterIdx) + "/" +
        std::to_string(mCurrentCluster.size());
    break;
  }
  if (!mFilteredBlocks.empty())
    s += " [" + std::to_string(mFilteredBlocks.size()) + "]";
  return s;
}
