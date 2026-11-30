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
#ifndef MGLIGHTFW_DEVICECONFIG_H
#define MGLIGHTFW_DEVICECONFIG_H

#include <cstdint>
#include <string>

#include "bleln/BLELNCrypto.h"

#define DEVICE_CONFIG_ROLE_AUTO     'A'
#define DEVICE_CONFIG_ROLE_SERVER   'S'
#define DEVICE_CONFIG_ROLE_CLIENT   'C'

#define CONFIGMANAGER_KEY_PSK       "psk"
#define CONFIGMANAGER_KEY_SSID      "ssid"
#define CONFIGMANAGER_KEY_PICKLOCK  "picklock"
#define CONFIGMANAGER_KEY_UID       "uid"
#define CONFIGMANAGER_KEY_TIMEZONE  "tz"
#define CONFIGMANAGER_KEY_ROLE      "role"
#define CONFIGMANAGER_KEY_CERTSIGN  "cert_sign"

#define CONFIGMANAGER_KEY_DLI       "dli"
#define CONFIGMANAGER_KEY_DS        "ds"
#define CONFIGMANAGER_KEY_DE        "de"
#define CONFIGMANAGER_KEY_SSD       "ssd"
#define CONFIGMANAGER_KEY_SRD       "srd"

class DeviceConfig {
public:
    DeviceConfig();

    // Base
    std::string getSsid() const;
    std::string getPsk() const;
    std::string getTimezone() const;
    char getRole() const;

    void setSsid(std::string v);
    void setPsk(std::string v);
    void setTimezone(std::string v);
    void setRole(char role);

    // Identity
    std::string getUid() const;
    std::string getPicklock() const;
    const uint8_t* getCertSign() const;

    void setUid(std::string v);
    void setPicklock(std::string v);
    void setCertSign(const uint8_t* sign64);
    bool setCertSignFromBase64(const std::string& b64);

    // Factory keys
    const uint8_t* getManuPubKey() const;
    const uint8_t* getMyPrivateKey() const;
    const uint8_t* getMyPublicKey() const;
    bool hasValidFactoryKeys() const;

    // Day schedule
    void setDli(int v);
    void setDs(int v);
    void setDe(int v);
    void setSsd(int v);
    void setSrd(int v);

    int getDli() const;
    int getDs() const;
    int getDe() const;
    int getSsd() const;
    int getSrd() const;

    float getSunIntensity(uint32_t dayTime, float lastIntensity) const;

    bool loadConfig();
    void writeBaseConfig();
    void writeIdConfig();
    void writeDayConfig() const;

    void factoryReset();

private:
    static char normalizeRole(char rawRole);

    // Base
    std::string ssid;
    std::string psk;
    std::string tz = "UTC0";
    char role = DEVICE_CONFIG_ROLE_AUTO;

    // Identity
    std::string uid = "-1";
    std::string picklock;
    uint8_t certSign[bleln::BLELNCrypto::P256_SIG_LEN]{};

    // Factory keys
    uint8_t manuPubKey[bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN]{};
    uint8_t myPrivateKey[bleln::BLELNCrypto::P256_PRIV_KEY_LEN]{};
    uint8_t myPublicKey[bleln::BLELNCrypto::P256_PUB_KEY_RAW_LEN]{};
    bool factoryKeysLoaded = false;

    // Day schedule
    int dli = 0; // Daylight intensity (promile: 0..1000)
    int ds  = 0; // Day start (min since 00:00)
    int de  = 0; // Day end (min since 00:00)
    int ssd = 0; // Sunset duration (min)
    int srd = 0; // Sunrise duration (min)
};

#endif // MGLIGHTFW_DEVICECONFIG_H
