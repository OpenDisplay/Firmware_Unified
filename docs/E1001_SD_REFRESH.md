# E1001 display refresh with a microSD card inserted

On December 17, 2026 (Eastern time), one reTerminal E1001 displayed the requested
frame after experimental firmware changed how it handed the shared SPI bus from
the card to the panel. The card stayed inserted throughout. This is evidence for
an SD interaction. The electrical cause and the minimum fix remain open.

## What failed

On firmware `e7c5f1a5`, BLE acknowledged uploads and the serial log recorded a
complete 48,000-byte frame for the 800 × 480 monochrome panel. The Brio still saw
the previous screen. Rebooting changed the boot image, but the next frame B
upload again left the screen unchanged. A completed transfer alone cannot show
whether the panel displayed the new pixels.

## What changed

The SD socket has its own active-high power enable on GPIO16. It shares clock
(GPIO7) and MOSI (GPIO9) with the panel. The card uses CS14 and MISO8, the panel
uses CS10, and a low level on GPIO15 indicates an inserted card.

| During panel traffic | Baseline | Experiment |
| --- | --- | --- |
| SD power enable | Low | High |
| SD chip select | Low | High (deselected) |
| Card preparation for this session | None for a switched socket | CMD0 confirmed SPI idle |

The experimental branch in `od_sd_esp_prepare_panel()` checks the E1001 pin
mapping and card presence. It quiesces storage, parks the panel CS, drives SD CS
high, powers the socket and waits 300 ms. It then sends CMD0 and checks the idle
response. It releases the SD SPI driver while holding power and CS high. The
panel can then use the bus. Rail release or shutdown returns the SD socket to
its powered-off state. If SPI preparation fails, the experiment blocks that
panel acquisition. The probe neither mounts the filesystem nor writes to the card.

Seeed's [E1001 startup](https://github.com/Seeed-Projects/OSHW-reTerminal-Series-E-D/blob/8c8cd7ed3df6bc451c52f62aae5ced0b46cdf4a8/examples/official/SenseCraft_HMI/src/boards/reterminal_e1001/reterminal_e1001.cpp#L43-L68)
powers and deselects the card before display initialization and later attempts
to mount it. SenseCraft's [image draw](https://github.com/Seeed-Projects/OSHW-reTerminal-Series-E-D/blob/8c8cd7ed3df6bc451c52f62aae5ced0b46cdf4a8/examples/official/SenseCraft_HMI/src/APP/app_view.cpp#L725-L759)
holds a [shared SPI lock](https://github.com/Seeed-Projects/OSHW-reTerminal-Series-E-D/blob/8c8cd7ed3df6bc451c52f62aae5ced0b46cdf4a8/examples/official/SenseCraft_HMI/src/hal/hal.cpp#L53-L70).
Its [bus release](https://github.com/Seeed-Projects/OSHW-reTerminal-Series-E-D/blob/8c8cd7ed3df6bc451c52f62aae5ced0b46cdf4a8/examples/official/SenseCraft_HMI/src/boards/common/sd_card.cpp#L140-L143)
deselects devices without switching off card power.

## Bench record

The isolated build used the same N32R8 external-UART debug and H3 STORE
configuration as the baseline. The partition CSV filename changed for worker
compatibility. The binary partition table matched USB readback. App-only BLE OTA
preserved the 2,348-byte stored configuration byte for byte. The worker confirmed
the running experimental commit `4901f274639b456d1d1bfeed8b4f6b5ab69e6291`
from the local checkout. The production firmware repository was unchanged.

| Observation | Baseline | Experimental frame B |
| --- | --- | --- |
| Upload acknowledged | Yes | Yes, 2,558 of 2,558 compressed bytes |
| UART time from EPD refresh to draw completion | 9.99 s | 4.84 s |
| Requested QR after draw | Absent | Exact match |
| Requested QR 10 seconds later | Absent | Exact match |

The baseline timing comes from the pre-reboot trace. The post-reboot retry
also missed both QR checks. On the experimental draw the firmware logged CMD0
idle before panel power-up and SD shutdown after refresh. These are firmware
events. No probe measured GPIO voltage or bus waveforms.

The Brio captured 1080p over USB 2 with exposure −2, focus 60 and white balance
4200 K. The starting image lacked the requested QR. The final image showed the
new frame, corner marks and three-pixel stripes. UART capture recorded no losses.
This was an automated observation. A formal glass check still requires a human.

## Follow-up

Repeat alternating A/B draws with fresh QR payloads across cold boots and warm
refreshes, both with and without a card. Compare a powered, deselected card
with and without CMD0 using the same settling delay. Test multiple cards and
verify storage access after drawing. Check how an unresponsive card affects
boot and display availability before adopting the change. To investigate
possible loading by an unpowered card, measure SD supply, CS, clock and MOSI
during both sequences.
