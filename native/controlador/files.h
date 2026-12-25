// Los archivos que este programa acepta instalar, por su SHA256. Con otro contenido no hace nada.
#pragma once

namespace files {

/// libusb-win32 1.4.0.2, firmado por Microsoft (Windows Hardware Compatibility Publisher).
constexpr char Driver[] = "cda0070fe4f7c5de5d3bb06fa6d7e29e6f6740c0f2fa319fb5c1af235d78d616";
constexpr char Library[] = "0cd18719d5701e9cc642fc93a83f13830931d6f29f664fedbdf212bcb7c349bd";
/// AppleMobileDeviceSupport64.msi 19.4.0.10. Debe coincidir con src/core/device/drivers.ts.
constexpr char AppleSupport[] = "b60533fb54e7bd81ffc52d99678a9cce04e58cb54a76281bd7b1309f20d360e9";

}  // namespace files
