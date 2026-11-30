/**
    MioGiapicco Light Firmware - Firmware for Light Device of MioGiapicco system
    Copyright (C) 2023  Dawid Kulpa

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>. 

    Please feel free to contact me at any time by email <dawidkulpadev@gmail.com>
*/
#include "DeviceConfig.h"

#include <cstring>
#include <utility>

#include <Arduino.h>
#include <Preferences.h>
#include <mbedtls/base64.h>

namespace {

bool base64DecodeExact(const std::string& in, uint8_t* out, size_t expectedLen) {
    if (out == nullptr || in.empty()) {
        return false;
    }

    size_t decodedLen = 0;
    const int rc = mbedtls_base64_decode(
        out, expectedLen, &decodedLen,
        reinterpret_cast<const unsigned char*>(in.data()), in.size()
    );
    if (rc != 0 || decodedLen != expectedLen) {
        Serial.printf("[E] DeviceConfig - base64Decode failed (rc=%d, len=%u)\r\n",
                      rc, static_cast<unsigned>(decodedLen));
        return false;
    }
    return true;
}

} // namespace

DeviceConfig::DeviceConfig() = default;

char DeviceConfig::normalizeRole(char rawRole) {
    switch (rawRole) {
        case '0':
        case DEVICE_CONFIG_ROLE_AUTO:
            return DEVICE_CONFIG_ROLE_AUTO;
        case '1':
        case DEVICE_CONFIG_ROLE_SERVER:
            return DEVICE_CONFIG_ROLE_SERVER;
        case '2':
        case DEVICE_CONFIG_ROLE_CLIENT:
            return DEVICE_CONFIG_ROLE_CLIENT;
        default:
            return DEVICE_CONFIG_ROLE_AUTO;
    }
}

std::string DeviceConfig::getSsid() const {
    return ssid;
}

std::string DeviceConfig::getPsk() const {
    return psk;
}

std::string DeviceConfig::getTimezone() const {
    return tz;
}

char DeviceConfig::getRole() const {
    return role;
}

void DeviceConfig::setSsid(std::string v) {
    ssid = std::move(v);
}

void DeviceConfig::setPsk(std::string v) {
    psk = std::move(v);
}

void DeviceConfig::setTimezone(std::string v) {
    tz = std::move(v);
}

void DeviceConfig::setRole(char v) {
    role = normalizeRole(v);
}

std::string DeviceConfig::getUid() const {
    return uid;
}

std::string DeviceConfig::getPicklock() const {
    return picklock;
}

void DeviceConfig::setCertSign(const uint8_t* sign64) {
    if (sign64 != nullptr) {
        std::memcpy(certSign, sign64, bleln::BLELNCrypto::P256_SIG_LEN);
    }
}

const uint8_t* DeviceConfig::getCertSign() const {
    return certSign;
}

void DeviceConfig::setUid(std::string v) {
    uid = std::move(v);
}

void DeviceConfig::setPicklock(std::string v) {
    picklock = std::move(v);
}

bool DeviceConfig::setCertSignFromBase64(const std::string& b64) {
    uint8_t tmp[bleln::BLELNCrypto::P256_SIG_LEN]{};
    if (!base64DecodeExact(b64, tmp, sizeof(tmp))) {
        return false;
    }
    std::memcpy(certSign, tmp, sizeof(certSign));
    return true;
}

const uint8_t* DeviceConfig::getManuPubKey() const {
    return manuPubKey;
}

const uint8_t* DeviceConfig::getMyPrivateKey() const {
    return myPrivateKey;
}

const uint8_t* DeviceConfig::getMyPublicKey() const {
    return myPublicKey;
}

bool DeviceConfig::hasValidFactoryKeys() const {
    return factoryKeysLoaded;
}

bool DeviceConfig::loadConfig() {
    Preferences prefs;

    // 1. Base settings (read-only)
    if (prefs.begin("base", true)) {
        ssid = prefs.getString(CONFIGMANAGER_KEY_SSID, "").c_str();
        psk  = prefs.getString(CONFIGMANAGER_KEY_PSK, "").c_str();
        tz   = prefs.getString(CONFIGMANAGER_KEY_TIMEZONE, "UTC0").c_str();
        role = normalizeRole(prefs.getChar(CONFIGMANAGER_KEY_ROLE, DEVICE_CONFIG_ROLE_AUTO));
        prefs.end();
    } else {
        ssid.clear();
        psk.clear();
        tz   = "UTC0";
        role = DEVICE_CONFIG_ROLE_AUTO;
    }

    // 2. Factory keys & factory signature (read-only)
    uint8_t factorySign[bleln::BLELNCrypto::P256_SIG_LEN]{};
    bool hasFactorySign = false;
    factoryKeysLoaded   = false;

    if (prefs.begin("cert", true)) {
        const size_t manuLen = prefs.getBytes("manu_pub", manuPubKey, sizeof(manuPubKey));
        const size_t privLen = prefs.getBytes("dev_priv", myPrivateKey, sizeof(myPrivateKey));
        const size_t pubLen  = prefs.getBytes("dev_pub", myPublicKey, sizeof(myPublicKey));
        const size_t sigLen  = prefs.getBytes("pc_sign", factorySign, sizeof(factorySign));
        prefs.end();

        hasFactorySign    = (sigLen == sizeof(factorySign));
        factoryKeysLoaded = (manuLen == sizeof(manuPubKey)) &&
                            (privLen == sizeof(myPrivateKey)) &&
                            (pubLen == sizeof(myPublicKey)) &&
                            hasFactorySign;
    }

    // 3. Identity (read-only, z fallbackiem do fabrycznego cert/pc_sign na nowym urządzeniu)
    bool hasAssignedSign = false;
    uid = "-1";
    picklock.clear();
    std::memset(certSign, 0, sizeof(certSign));

    if (prefs.begin("id", true)) {
        uid      = prefs.getString(CONFIGMANAGER_KEY_UID, "-1").c_str();
        picklock = prefs.getString(CONFIGMANAGER_KEY_PICKLOCK, "").c_str();
        const size_t idSigLen = prefs.getBytes(CONFIGMANAGER_KEY_CERTSIGN, certSign, sizeof(certSign));
        hasAssignedSign = (idSigLen == sizeof(certSign));
        prefs.end();
    }

    if (!hasAssignedSign && hasFactorySign) {
        std::memcpy(certSign, factorySign, sizeof(certSign));
    }

    // 4. Day schedule (read-only)
    if (prefs.begin("day", true)) {
        dli = prefs.getInt(CONFIGMANAGER_KEY_DLI, 0);
        ds  = prefs.getInt(CONFIGMANAGER_KEY_DS, 0);
        de  = prefs.getInt(CONFIGMANAGER_KEY_DE, 0);
        ssd = prefs.getInt(CONFIGMANAGER_KEY_SSD, 0);
        srd = prefs.getInt(CONFIGMANAGER_KEY_SRD, 0);
        prefs.end();
    }

    return factoryKeysLoaded;
}

void DeviceConfig::setDli(int v) { dli = v; }
void DeviceConfig::setDs(int v)  { ds = v; }
void DeviceConfig::setDe(int v)  { de = v; }
void DeviceConfig::setSsd(int v) { ssd = v; }
void DeviceConfig::setSrd(int v) { srd = v; }

int DeviceConfig::getDli() const { return dli; }
int DeviceConfig::getDs() const  { return ds; }
int DeviceConfig::getDe() const  { return de; }
int DeviceConfig::getSsd() const { return ssd; }
int DeviceConfig::getSrd() const { return srd; }

float DeviceConfig::getSunIntensity(uint32_t dayTime, float lastIntensity) const {
    if (dli <= 0 || de <= ds) {
        return 0.0f;
    }

    const int mins = static_cast<int>(dayTime / 60u);
    const double lastPerc = (static_cast<double>(lastIntensity) * 10.0) / static_cast<double>(dli);
    double perc = 0.0;

    if (mins >= (ds + srd) && mins <= (de - ssd)) {
        // Full day
        perc = 1.0;
    } else if (srd > 0 && mins > ds && mins < (ds + srd)) {
        // Sunrise
        const double a = 1.0 / static_cast<double>(srd);
        const double b = -a * static_cast<double>(ds);
        perc = (a * static_cast<double>(mins)) + b;
        if (perc < lastPerc) {
            perc = lastPerc;
        }
    } else if (ssd > 0 && mins > (de - ssd) && mins < de) {
        // Sunset
        const double a = -1.0 / static_cast<double>(ssd);
        const double b = -a * static_cast<double>(de);
        perc = (a * static_cast<double>(mins)) + b;
        if (perc > lastPerc) {
            perc = lastPerc;
        }
    } else {
        // Night
        perc = 0.0;
    }

    if (perc < 0.0) perc = 0.0;
    if (perc > 1.0) perc = 1.0;

    return static_cast<float>(perc * static_cast<double>(dli) / 10.0);
}

void DeviceConfig::writeBaseConfig() {
    Preferences prefs;
    if (prefs.begin("base", false)) {
        prefs.putString(CONFIGMANAGER_KEY_SSID, ssid.c_str());
        prefs.putString(CONFIGMANAGER_KEY_PSK, psk.c_str());
        prefs.putString(CONFIGMANAGER_KEY_TIMEZONE, tz.c_str());
        prefs.putChar(CONFIGMANAGER_KEY_ROLE, role);
        prefs.end();
    }
}

void DeviceConfig::writeIdConfig() {
    Preferences prefs;
    if (prefs.begin("id", false)) {
        prefs.putString(CONFIGMANAGER_KEY_UID, uid.c_str());
        prefs.putBytes(CONFIGMANAGER_KEY_CERTSIGN, certSign, sizeof(certSign));
        prefs.putString(CONFIGMANAGER_KEY_PICKLOCK, picklock.c_str());
        prefs.end();
    }
}

void DeviceConfig::writeDayConfig() const {
    Preferences prefs;
    if (prefs.begin("day", false)) {
        prefs.putInt(CONFIGMANAGER_KEY_DLI, dli);
        prefs.putInt(CONFIGMANAGER_KEY_DS, ds);
        prefs.putInt(CONFIGMANAGER_KEY_DE, de);
        prefs.putInt(CONFIGMANAGER_KEY_SSD, ssd);
        prefs.putInt(CONFIGMANAGER_KEY_SRD, srd);
        prefs.end();
    }
}

void DeviceConfig::factoryReset() {
    Preferences prefs;

    if (prefs.begin("base", false)) {
        prefs.remove(CONFIGMANAGER_KEY_SSID);
        prefs.remove(CONFIGMANAGER_KEY_PSK);
        prefs.remove(CONFIGMANAGER_KEY_TIMEZONE);
        prefs.remove(CONFIGMANAGER_KEY_ROLE);
        prefs.end();
    }

    uint8_t factoryCertSign[bleln::BLELNCrypto::P256_SIG_LEN]{};
    bool hasFactorySign = false;
    if (prefs.begin("cert", true)) {
        hasFactorySign = (prefs.getBytes("pc_sign", factoryCertSign, sizeof(factoryCertSign)) == sizeof(factoryCertSign));
        prefs.end();
    }

    if (prefs.begin("id", false)) {
        prefs.remove(CONFIGMANAGER_KEY_UID);
        prefs.remove(CONFIGMANAGER_KEY_PICKLOCK);
        if (hasFactorySign) {
            prefs.putBytes(CONFIGMANAGER_KEY_CERTSIGN, factoryCertSign, sizeof(factoryCertSign));
        } else {
            prefs.remove(CONFIGMANAGER_KEY_CERTSIGN);
        }
        prefs.end();
    }

    if (prefs.begin("day", false)) {
        prefs.remove(CONFIGMANAGER_KEY_DLI);
        prefs.remove(CONFIGMANAGER_KEY_DS);
        prefs.remove(CONFIGMANAGER_KEY_DE);
        prefs.remove(CONFIGMANAGER_KEY_SSD);
        prefs.remove(CONFIGMANAGER_KEY_SRD);
        prefs.end();
    }
}