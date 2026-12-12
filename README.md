# ESP32 UWB DW3000

The DW3000 library in this repository was developed by NConcepts.

This project uses MakerFabs DW3000 UWB ESP32 modules.

This code is written for our [work](https://www.arxiv.org/abs/2505.09393) "UMotion: Uncertainty-driven Human Motion Estimation from Inertial and Ultra-wideband Units".

## Description

Anchor-tag (AT): measuring the distance from one tag to multiple anchors
![Anchor tag](fig/AT.png)

Distance-matrix (DM): measuring the distance matrix among all nodes
![Distance matrix](fig/DM.png)

```bash
src
├── at_dstwr  # Anchor tag: double-sided two way ranging
│   ├── main.cpp  # setup() and loop()
│   ├── uwb.cpp  # ranging protocal
│   └── uwb.h  # constants, declaration
├── at_sstwr # Anchor tag: single-sided two way ranging
│   ├── main.cpp
│   ├── uwb.cpp
│   └── uwb.h
├── dm_dstwr  # Distance matrix: double-sided two way ranging
│   ├── main.cpp
│   ├── uwb.cpp
│   └── uwb.h
├── dm_sstwr  # Distance matrix: single-sided two way ranging
│   ├── main.cpp
│   ├── uwb.cpp
│   └── uwb.h
└── platformio.ini
```

## Getting started

### Current nine-node distance-matrix setup

`dm_sstwr_u1` through `dm_sstwr_u9` run A through I. B remains the polling
master/collector; G, H and I are additional firefighter workers and dynamic
gateway candidates, like C through F.

| Node | Environment | UID | Upload/monitor port |
| --- | --- | --- | --- |
| A | `dm_sstwr_u1` | 10 | COM4 |
| B | `dm_sstwr_u2` | 14 | COM3 |
| C | `dm_sstwr_u3` | 18 | COM8 |
| D | `dm_sstwr_u4` | 22 | COM5 |
| E | `dm_sstwr_u5` | 26 | COM7 |
| F | `dm_sstwr_u6` | 30 | COM9 |
| G | `dm_sstwr_u7` | 34 | COM10 |
| H | `dm_sstwr_u8` | 38 | COM11 |
| I | `dm_sstwr_u9` | 42 | COM12 |

Keep both port fields in `platformio.ini` aligned with each board's Windows
port name (for example `COM10`, without an underscore).
Build with `pio run -e dm_sstwr_u7`; upload with
`pio run -e dm_sstwr_u7 -t upload` (likewise for the other nodes).
Reflash **all nine boards**, including A-F: older firmware does not recognize
the new UIDs or the added pair indices. Monitor B with
`pio device monitor -e dm_sstwr_u2`.

The firmware now measures all 36 pairs. `src/dm_sstwr/topology.h` defines the
roster and pair order shared by both gateway variants. The original 15 A-F
pair indices are preserved; 21 new pairs are appended. B measures its eight
direct links first so every reachable worker can serve as a gateway in that
scan. Status masks are 64-bit hexadecimal values (all 36 bits: `0xFFFFFFFFF`).
The dynamic radio scan budget is 13840 ms with a 900 ms serial allowance.
This is a ceiling, not a fixed interval: successful exchanges finish sooner.
Direct pairs reserve 50 ms each; gateway pairs reserve 480 ms each so B can
wait for a complete failure report even when an endpoint is powered off.
A gateway is not counted as silent if B shortened the wait or failed to send.

The serial monitor table shows pairs 1-18 on the left and 19-36 on the right
in 18 rows. Use a terminal at least 117 characters wide to avoid wrapping.
Each half lists distance, RSSI, status and age; unavailable values display `--`.

PlatformIO monitor logs and `raspi/data_save.py` retain all new fields.
The existing Raspberry Pi GAT/position-analysis scripts still model A-F only;
their six-node models and visualizations are not expanded by this firmware
change.

### Original project examples

1. Clone the repository onto your local system.
2. Connect the ESP32 UWB3000 and modify `upload_port` and `monitor_port` in `platformio.ini`.
    > U1 is the initiator
    - AT: `env:at_sstwr/dstwr_u<1-6>`. 
    - DM: `env:dm_sstwr/dstwr_u<1-6>`
3. Modify `NUM_NODES` and `INTERVAL` in `uwb.h`
4. Upload the code `pio run -e <env name>` to each device

## Citation

If you find this code useful in your research, please cite:

```bibtex
@inproceedings{liu2025umotion,
  title={UMotion: Uncertainty-driven Human Motion Estimation from Inertial and Ultra-wideband Units},
  author={Liu, Huakun and Ota, Hiroki and Wei, Xin and Hirao, Yutaro and Perusquia-Hernandez, Monica and Uchiyama, Hideaki and Kiyokawa, Kiyoshi},
  booktitle={Proceedings of the Computer Vision and Pattern Recognition Conference},
  pages={7085--7094},
  year={2025}
}
```

## TODO

- [ ] IMU (BNO086)-UWB (DW3000) sensing

## Misc

Note: If you encounter any issues or have questions, feel free to open an issue. You may also contact me via the email address: liu.huakun.li0@is.naist.jp.
