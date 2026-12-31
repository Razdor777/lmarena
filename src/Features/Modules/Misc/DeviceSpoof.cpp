//
// Created by vastrakai on 7/3/2024.
//

#include "DeviceSpoof.hpp"

#include <Features/FeatureManager.hpp>
#include <Features/Events/ConnectionRequestEvent.hpp>
#include <Features/Events/PacketOutEvent.hpp>
#include <SDK/Minecraft/Network/ConnectionRequest.hpp>
#include <SDK/Minecraft/Network/Packets/LoginPacket.hpp>
#include <SDK/SigManager.hpp>
#include <Utils/Buffer.hpp>
#include "EditionFaker.hpp"

#include <spdlog/spdlog.h>

static uintptr_t deviceModelAddr;

// Адрес резолвится ЗДЕСЬ, в момент инжекта, а не кэшируется в onInit:
// порядок инициализации модулей vs SigManager в разных билдах плавал, и
// закэшированный 0 тихо убивал самый первый inject() — модуль числился
// включённым, патч не стоял, а ручной тоггл «чинил» просто потому, что
// к тому моменту сигнатура уже была готова и onEnable звали заново.
static uintptr_t resolveDeviceModelAddr()
{
    uintptr_t addr = SigManager::ConnectionRequest_create_DeviceModel;
    if (addr != 0) deviceModelAddr = addr;
    return addr != 0 ? addr : deviceModelAddr;
}

void DeviceSpoof::onInit()
{
    deviceModelAddr = resolveDeviceModelAddr();
    spdlog::info("[DeviceSpoof] DeviceModel sig @ 0x{:X}",
                 deviceModelAddr);
}

bool DeviceSpoof::inject() {
    // Идемпотентность: повторный onEnable без onDisable (перезагрузка
    // конфига и т.п.) не должен перечитывать originalData уже из-под
    // установленного патча — иначе eject() «восстановит» байты патча.
    if (mInjected) return true;

    const uintptr_t addr = resolveDeviceModelAddr();

    // If the signature did not resolve, patching would write into address 0.
    // Bail out (and report) instead of crashing the game.
    if (addr == 0)
    {
        spdlog::error("[DeviceSpoof] signature not found, cannot inject");
        return false;
    }

    MemUtils::ReadBytes((void *) addr, originalData, sizeof(originalData));

    MemUtils::NopBytes(addr, 7);
    patchPtr = AllocateBuffer((void *) addr);
    if (!patchPtr)
    {
        spdlog::error("[DeviceSpoof] AllocateBuffer failed @ 0x{:X}", addr);
        MemUtils::writeBytes(addr, originalData, sizeof(originalData));
        return false;
    }
    MemUtils::writeBytes((uintptr_t) patchPtr, patch, sizeof(patch));

    auto toOriginalAddrRip4 = MemUtils::GetRelativeAddress((uintptr_t) patchPtr + sizeof(patch) + 1,
                                                           addr + sizeof(originalData));

    MemUtils::writeBytes((uintptr_t) patchPtr + sizeof(patch), "\xE9", 1);
    MemUtils::writeBytes((uintptr_t) patchPtr + sizeof(patch) + 1, &toOriginalAddrRip4, sizeof(int32_t));

    auto newRelRip4 = MemUtils::GetRelativeAddress(addr + 1, (uintptr_t) patchPtr);

    MemUtils::writeBytes(addr, "\xE9", 1);
    MemUtils::writeBytes(addr + 1, &newRelRip4, sizeof(int32_t));

    // Верификация: перечитаем первый байт — там обязан стоять jmp (0xE9).
    // Если запись молча не легла, честно сообщаем и откатываемся (mInjected
    // выставляем до eject(), иначе он выйдет по guard'у и не восстановит).
    mInjected = true;
    unsigned char check = 0;
    MemUtils::ReadBytes((void *) addr, &check, 1);
    if (check != 0xE9)
    {
        spdlog::error("[DeviceSpoof] patch verify failed @ 0x{:X} (got 0x{:02X})",
                      addr, check);
        eject();
        return false;
    }
    spdlog::info("[DeviceSpoof] injected @ 0x{:X}", addr);
    return true;
}

void DeviceSpoof::eject()
{
    if (!mInjected) return;

    mInjected = false;
    const uintptr_t addr = resolveDeviceModelAddr();
    if (addr != 0)
        MemUtils::writeBytes(addr, originalData, sizeof(originalData));
    if (patchPtr)
    {
        FreeBuffer(patchPtr);
        patchPtr = nullptr;
    }
}

void DeviceSpoof::spoofMboard() {
    // Без патча писать некуда: раньше здесь был прямой writeBytes в
    // patchPtr+2 — при неудачном inject() это запись в nullptr+2.
    if (!mInjected || !patchPtr) return;

    auto editionFaker = gFeatureManager->mModuleManager->getModule<EditionFaker>();

    if(!editionFaker || !editionFaker->mEnabled){
        DeviceModel = StringUtils::generateMboard(7);
    }
    else{
        DeviceModel = StringUtils::generateMboard(editionFaker->mOs.as<int>());
    }

    auto newDeviceModel = reinterpret_cast<uintptr_t>(&DeviceModel);
    MemUtils::writeBytes((uintptr_t) patchPtr + 2, (void *) &newDeviceModel, sizeof(uintptr_t));
}

void DeviceSpoof::onEnable()
{
    // Слушатель регистрируем ВСЕГДА, даже если инжект сейчас не удался:
    // onConnectionRequestEvent доинжектит патч перед самым запросом —
    // первое же подключение сессии будет спуфнутым, без ручного тогла.
    const bool ok = inject();
    if (ok)
    {
        // inject() allocated patchPtr, so the model pointer can be filled in now.
        spoofMboard();
    }
    else
    {
        spdlog::warn("[DeviceSpoof] inject failed on enable — will retry "
                     "on the first connection request");
    }

    gFeatureManager->mDispatcher->listen<ConnectionRequestEvent, &DeviceSpoof::onConnectionRequestEvent>(this);
}

void DeviceSpoof::onDisable()
{
    gFeatureManager->mDispatcher->deafen<ConnectionRequestEvent, &DeviceSpoof::onConnectionRequestEvent>(this);
    eject();
}

void DeviceSpoof::onConnectionRequestEvent(ConnectionRequestEvent& event)
{
    // Страховка: патч обязан стоять ДО того, как игра соберёт запрос
    // (oFunc зовётся после этого события) — доинжектим прямо здесь.
    if (!mInjected && !inject())
        spdlog::error("[DeviceSpoof] cannot inject before connection request");

    auto editionFaker = gFeatureManager->mModuleManager->getModule<EditionFaker>();
    std::string deviceId;

    if(!editionFaker || !editionFaker->mEnabled) {
        deviceId = StringUtils::generateUUID(7);
    }
    else {
        deviceId = StringUtils::generateUUID(editionFaker->mOs.as<int>());
    }

    event.mClientRandomId = StringUtils::generateCID();
    *event.mDeviceId = deviceId;
    *event.mSkinId = "Custom" + deviceId;
    *event.mSelfSignedId = StringUtils::generateUUID(7);

    spoofMboard();
}

/* // Example of a connection request json
{
"AnimatedImageData": [],
"ArmSize": "wide",
"CapeData": "redacted",
"CapeId": "",
"CapeImageHeight": 32,
"CapeImageWidth": 64,
"CapeOnClassicSkin": false,
"ClientRandomId": 24306,
"CompatibleWithClientSideChunkGen": true,
"CurrentInputMode": 1,
"DefaultInputMode": 1,
"DeviceId": "64a116be-2084-4331-a219-288007d1f25c",
"DeviceModel": "System Product Name ASUS",
"DeviceOS": 7,
"GameVersion": "1.21.21",
"GuiScale": -1,
"IsEditorMode": false,
"LanguageCode": "en_US",
"OverrideSkin": false,
"PersonaPieces": [],
"PersonaSkin": false,
"PieceTintColors": [],
"PlatformOfflineId": "",
"PlatformOnlineId": "",
"PlayFabId": "a0b41faabaa2b85a",
"PremiumSkin": true,
"SelfSignedId": "11a764b1-f857-4381-a16e-17a1b2a977b8",
"ServerAddress": ":0",
"SkinAnimationData": "",
"SkinColor": "#0",
"SkinData": "redacted",
"SkinGeometryData": "redacted",
"SkinGeometryDataEngineVersion": "MC4wLjA=",
"SkinId": "Custom64a116be-2084-4331-a219-288007d1f25c",
"SkinImageHeight": 64,
"SkinImageWidth": 64,
"SkinResourcePatch": "ewogICAiYW5pbWF0aW9ucyIgOiB7CiAgICAgICJtb3ZlLmFybXMiIDogImFuaW1hdGlvbi5wbGF5ZXIubW92ZS5hcm1zLnpvbWJpZSIKICAgfSwKICAgImdlb21ldHJ5IiA6IHsKICAgICAgImRlZmF1bHQiIDogImdlb21ldHJ5Lk1pbmlHYW1lTWFzdGVycy5Xb2xmR2xpZGVyIgogICB9Cn0K",
"ThirdPartyName": "M1tchellPZDC",
"ThirdPartyNameOnly": false,
"TrustedSkin": true,
"UIProfile": 0
}
*/

/*static std::vector<std::string> deviceModels = {
    "Microsoft Surface Pro 9",
    "Dell XPS 13",
    "HP Spectre x360",
    "Lenovo ThinkPad X1 Carbon Gen 11",
    "ASUS ZenBook 14",
    "Acer Swift 5",
    "Razer Blade 15",
    "MSI Creator Z16",
    "HP Elite Dragonfly G3",
    "Dell Latitude 7420",
    "Lenovo Yoga 9i",
    "Microsoft Surface Laptop Studio",
    "ASUS ROG Zephyrus G14",
    "Dell Precision 5570",
    "Lenovo Legion 7i",
    "HP Omen 16",
    "Microsoft Surface Go 3",
    "ASUS ExpertBook B9",
    "Samsung Galaxy Book3 Pro 360",
    "Acer Predator Helios 300"
};

// Can't be used until i figure out how to resign jwt with its private key

void DeviceSpoof::onPacketOutEvent(PacketOutEvent& event)
{
    if (event.mPacket->getId() != PacketID::Login) return;

    auto loginPacket = event.getPacket<LoginPacket>();

    auto json = loginPacket->mConnectionRequest->toJson();
    spdlog::info("[device spoof] {}", json.dump(4));
    json["DeviceId"] = StringUtils::generateUUID();
    json["SkinId"] = "Custom" + json["DeviceId"].get<std::string>();
    json["SelfSignedId"] = StringUtils::generateUUID();
    json["DeviceModel"] = deviceModels[MathUtils::random(0, deviceModels.size() - 1)];
    loginPacket->mConnectionRequest->fromJson(json);
    loginPacket->mConnectionRequest->generateSignature();
    spdlog::info("[device spoof] successfully spoofed device information [{}]", loginPacket->mConnectionRequest->toString());
}*/