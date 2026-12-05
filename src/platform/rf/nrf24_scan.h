/*
 * SPDX-FileCopyrightText: 2026 Bruce CardputerZero Community
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#pragma once

namespace platform {

// --nrf24-scan [seconds] [mode]: receive-only 2.4 GHz channel scanner on the
// nRF24L01(+) half of a Pingequa Hydra RF cap. Holds the radio in RX and reads
// the RPD (received power detector, > -64 dBm) bit on each of the 126 channels
// (2400-2525 MHz), like the RF24 "scanner" example. Never transmits.
//   mode "bars"    (default) one activity line per sweep batch, 3 channels/column
//   mode "summary" busiest channels and 802.11 channel 1/6/11 load at the end
// Pins: NRF24_CS_GPIO (22), NRF24_CE_GPIO (23), CC1101_CS_GPIO held high (14),
// spidev NRF24_SPIDEV (/dev/spidev0.1, then 0.0).
int nrf24_scan_main(int argc, char** argv);

} // namespace platform
