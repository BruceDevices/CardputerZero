/*
 * SPDX-FileCopyrightText: 2026 Bruce CardputerZero Community
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include "nrf24_scan.h"

#include "cap_bringup.h"
#include "cc1101.h" // probe_nrf24

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__linux__)
#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace platform {
namespace {

constexpr int kChannels = 126;      // RF_CH 0..125 -> 2400..2525 MHz
constexpr int kPerColumn = 3;       // 126 / 3 = 42 columns fit the 320 px log
constexpr int kColumns = kChannels / kPerColumn;
constexpr uint32_t kSpeedHz = 1000000;

// nRF24L01 registers / commands
constexpr uint8_t kRegConfig = 0x00;
constexpr uint8_t kRegEnAa = 0x01;
constexpr uint8_t kRegEnRxAddr = 0x02;
constexpr uint8_t kRegRfCh = 0x05;
constexpr uint8_t kRegRfSetup = 0x06;
constexpr uint8_t kRegStatus = 0x07;
constexpr uint8_t kRegRpd = 0x09;
constexpr uint8_t kWReg = 0x20;
constexpr uint8_t kFlushRx = 0xE2;

int env_int_or(const char* name, int fallback) {
    const char* v = std::getenv(name);
    return (v && v[0] != '\0') ? static_cast<int>(std::strtol(v, nullptr, 0)) : fallback;
}

#if defined(__linux__)
struct Nrf24 {
    int spi = -1;
    int cs = -1;
    int ce = -1;
    int other_cs = -1;

    bool xfer(uint8_t* buf, size_t len) const {
        spi_ioc_transfer tr{};
        tr.tx_buf = reinterpret_cast<uintptr_t>(buf);
        tr.rx_buf = reinterpret_cast<uintptr_t>(buf);
        tr.len = static_cast<uint32_t>(len);
        tr.speed_hz = kSpeedHz;
        tr.bits_per_word = 8;
        gpio_line_set(cs, false);
        const bool ok = ioctl(spi, SPI_IOC_MESSAGE(1), &tr) >= 1;
        gpio_line_set(cs, true);
        return ok;
    }
    void write_reg(uint8_t reg, uint8_t value) const {
        uint8_t b[2] = {static_cast<uint8_t>(kWReg | reg), value};
        xfer(b, 2);
    }
    uint8_t read_reg(uint8_t reg) const {
        uint8_t b[2] = {reg, 0};
        xfer(b, 2);
        return b[1];
    }
    void command(uint8_t cmd) const {
        uint8_t b[1] = {cmd};
        xfer(b, 1);
    }
    void close_all() {
        if (ce >= 0) {
            gpio_line_set(ce, false);
            close(ce);
        }
        if (spi >= 0) {
            write_reg(kRegConfig, 0x00); // power down
            close(spi);
        }
        if (cs >= 0) close(cs);
        if (other_cs >= 0) close(other_cs);
        spi = cs = ce = other_cs = -1;
    }
};

char level_char(int hits, int samples) {
    if (hits <= 0 || samples <= 0) return '.';
    static const char kRamp[] = ":-=+*#@";
    const int idx = std::min<int>(6, (hits * 7) / samples);
    return kRamp[idx];
}

// 802.11b/g channel n is centred on 2407 + 5n MHz (n = 1..13), 22 MHz wide.
int wifi_center_rfch(int n) { return 7 + 5 * n; }
#endif

} // namespace

int nrf24_scan_main(int argc, char** argv) {
#if defined(__linux__)
    int seconds = 30;
    bool summary = false;
    if (argc >= 1 && argv[0] && argv[0][0] != '\0') seconds = std::max(1, std::atoi(argv[0]));
    if (argc >= 2 && argv[1] && std::strcmp(argv[1], "summary") == 0) summary = true;

    const CapBringupReport power = cap_bringup();
    std::fputs(power.text.c_str(), stdout);

    const char* dev_env = std::getenv("NRF24_SPIDEV");
    const std::string dev = spidev_pick({dev_env ? dev_env : "", "/dev/spidev0.1", "/dev/spidev0.0"});
    const int cs_gpio = env_int_or("NRF24_CS_GPIO", 22);
    const int ce_gpio = env_int_or("NRF24_CE_GPIO", 23);
    const int cc_cs_gpio = env_int_or("CC1101_CS_GPIO", 14);
    const char* chip = std::getenv("CAP_CS_CHIP") ? std::getenv("CAP_CS_CHIP") : "/dev/gpiochip0";
    if (dev.empty()) {
        std::puts("error: no spidev node (enable SPI: sudo raspi-config nonint do_spi 0)");
        return 1;
    }

    Nrf24 r;
    // Keep the CC1101 deselected so only the nRF24 drives MISO.
    gpio_claim_output(chip, static_cast<unsigned>(cc_cs_gpio), true, &r.other_cs);

    uint8_t status = 0;
    uint8_t config = 0;
    if (!probe_nrf24(dev.c_str(), cs_gpio, ce_gpio, status, config)) {
        std::printf("nRF24 not found (CS=G%d CE=G%d on %s, STATUS=0x%02X)\n", cs_gpio, ce_gpio,
                    dev.c_str(), status);
        std::puts("Seat the Hydra RF / Pingequa cap and run Detect again.");
        r.close_all();
        return 1;
    }
    std::printf("nRF24 found: CS=G%d CE=G%d %s STATUS=0x%02X\n", cs_gpio, ce_gpio, dev.c_str(), status);

    r.spi = open(dev.c_str(), O_RDWR);
    if (r.spi < 0) {
        std::printf("error: cannot open %s\n", dev.c_str());
        r.close_all();
        return 1;
    }
    uint8_t mode = SPI_MODE_0 | SPI_NO_CS;
    uint8_t bits = 8;
    uint32_t speed = kSpeedHz;
    ioctl(r.spi, SPI_IOC_WR_MODE, &mode);
    ioctl(r.spi, SPI_IOC_WR_BITS_PER_WORD, &bits);
    ioctl(r.spi, SPI_IOC_WR_MAX_SPEED_HZ, &speed);
    if (!gpio_claim_output(chip, static_cast<unsigned>(cs_gpio), true, &r.cs) ||
        !gpio_claim_output(chip, static_cast<unsigned>(ce_gpio), false, &r.ce)) {
        std::puts("error: cannot claim nRF24 CS/CE lines");
        r.close_all();
        return 1;
    }

    // Receive-only setup: no auto-ack, no CRC, 1 Mbps, max LNA gain, PRIM_RX.
    r.write_reg(kRegEnAa, 0x00);
    r.write_reg(kRegEnRxAddr, 0x01);
    r.write_reg(kRegRfSetup, 0x07);
    r.write_reg(kRegConfig, 0x03); // PWR_UP | PRIM_RX
    usleep(5000);                  // power-up settle (Tpd2stby 1.5 ms)
    r.write_reg(kRegStatus, 0x70);
    r.command(kFlushRx);

    std::printf("2.4 GHz scan %d s, receive only (RPD > -64 dBm)\n", seconds);
    if (!summary) {
        // Ruler: one column per 3 MHz; mark 802.11 channels 1, 6 and 11.
        std::string ruler(kColumns, ' ');
        for (int n : {1, 6, 11}) {
            const int col = wifi_center_rfch(n) / kPerColumn;
            const std::string tag = std::to_string(n);
            for (size_t i = 0; i < tag.size() && col + static_cast<int>(i) < kColumns; ++i) ruler[col + i] = tag[i];
        }
        std::printf("2400%*s2525\nW%s\n", kColumns - 7, "", ruler.c_str());
    }
    std::fflush(stdout);

    std::array<long, kChannels> total{};
    long sweeps = 0;
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < t_end) {
        std::array<int, kColumns> col_hits{};
        constexpr int kBatch = 8;
        for (int pass = 0; pass < kBatch; ++pass) {
            for (int ch = 0; ch < kChannels; ++ch) {
                r.write_reg(kRegRfCh, static_cast<uint8_t>(ch));
                gpio_line_set(r.ce, true);
                usleep(170); // 130 us RX settle + 40 us dwell
                gpio_line_set(r.ce, false);
                if (r.read_reg(kRegRpd) & 0x01) {
                    ++total[ch];
                    ++col_hits[ch / kPerColumn];
                }
            }
            ++sweeps;
        }
        if (!summary) {
            std::string line(kColumns, '.');
            for (int c = 0; c < kColumns; ++c) line[c] = level_char(col_hits[c], kBatch * kPerColumn);
            std::printf(" %s\n", line.c_str());
            std::fflush(stdout);
        }
    }

    // Summary (both modes): top channels and 802.11 1/6/11 occupancy.
    std::array<int, kChannels> order{};
    for (int i = 0; i < kChannels; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](int a, int b) { return total[a] > total[b]; });
    std::printf("\n%ld sweeps. Busiest channels:\n", sweeps);
    for (int i = 0; i < 6 && total[order[i]] > 0; ++i) {
        std::printf("  %d MHz (ch %d): %.0f%%\n", 2400 + order[i], order[i],
                    100.0 * static_cast<double>(total[order[i]]) / static_cast<double>(sweeps));
    }
    if (sweeps > 0 && total[order[0]] == 0) std::puts("  none above -64 dBm");
    for (int n : {1, 6, 11}) {
        const int c = wifi_center_rfch(n);
        long hits = 0;
        int width = 0;
        for (int ch = std::max(0, c - 10); ch <= std::min(kChannels - 1, c + 10); ++ch, ++width) hits += total[ch];
        std::printf("  Wi-Fi ch %-2d (%d MHz): %.1f%% busy\n", n, 2400 + c,
                    sweeps ? 100.0 * static_cast<double>(hits) / static_cast<double>(sweeps * width) : 0.0);
    }
    r.close_all();
    return 0;
#else
    (void)argc;
    (void)argv;
    std::puts("nRF24 scan needs Linux spidev");
    return 1;
#endif
}

} // namespace platform
