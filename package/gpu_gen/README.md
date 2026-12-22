# Generated Adreno 750v2 Firmware Headers (Not Checked Into Git)

`FirmwareBytes.inc` and `Nt01ZapImage.h` contain Qualcomm proprietary Adreno 750v2 (`0x43051401`) GMU/SQE/AQE/ZAP firmware extracted from the stock Lenovo Legion Y700 Gen 3 (`TB321FU`) firmware and are **intentionally excluded** from this repository.

## How to Generate

1. Extract the four Adreno firmware files listed in [`proprietary-files.txt`](../../proprietary-files.txt) from your own device's stock firmware (`ZUXOS 1.5.10.184` or compatible):
   - `a750_gmu.bin`
   - `a750_sqe.fw`
   - `a750_aqe.fw`
   - `a750_zap.mbn`
2. Place them under `../vendor_blobs/staged/adreno/` (or set `TB321FU_VENDOR_BLOBS=/path/to/staged/adreno`).
3. Run:
   ```sh
   python3 scripts/stage-tb321fu-adreno-fw.py
   ```
   This generates `package/gpu_gen/FirmwareBytes.inc` and `package/gpu_gen/Nt01ZapImage.h` locally (both are `.gitignore`d).
