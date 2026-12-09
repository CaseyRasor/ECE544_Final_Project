# Architecture overview

Three levels: the system (L0), inside the FPGA (L1), and the ESP32 and cloud
path (L1). GitHub renders the diagrams below.

## L0: system context

```mermaid
flowchart LR
  phone["Phone / laptop<br/>photos, live video"]
  viewers["Website viewers<br/>watch the FPGA camera"]
  cloud["Cloud relay<br/>Cloudflare Worker + Durable Object"]
  esp["ESP32-S3<br/>Wi-Fi to SPI bridge"]
  subgraph board["Nexys A7-100T"]
    fpga["FPGA<br/>MicroBlaze + CNN + JPEG codec"]
    ddr["DDR2 128 MB<br/>MicroBlaze app runs here"]
    flash["QSPI flash<br/>boot image, copied to DDR2"]
  end
  lcd["ST7796S LCD"]
  cam["OV5640 camera"]
  io["Switches, buttons, 7-seg"]
  pc["PC: UART console, JTAG"]

  phone <-->|"WSS: JPEG frames / class, timing"| cloud
  viewers <-->|"WSS: camera JPEG / quality"| cloud
  phone -.->|"local Wi-Fi page (HTTP)"| esp
  cloud <-->|"WSS over Wi-Fi"| esp
  esp <-->|"quad SPI 20 MHz"| fpga
  fpga --- ddr
  fpga --- flash
  fpga -->|"SPI 50 MHz"| lcd
  cam -->|"DVP + SCCB"| fpga
  io <--> fpga
  pc <--> fpga
```

- **Up:** browser JPEG → relay → ESP32 → FPGA: classified and drawn, ~18.5 fps.
- **Down:** camera → FPGA JPEG encoder → ESP32 → relay → up to 20 viewers, ~26 fps.
- **Standalone:** boots from QSPI flash; the app is copied to DDR2 and runs from there, not from on-chip BRAM.

## L1: inside the FPGA

```mermaid
flowchart TB
  subgraph cpu["CPU side (vendor IP)"]
    bram["Local BRAM 32 KB<br/>bootloader"]
    mb["MicroBlaze<br/>FreeRTOS: final_application"]
    mig["MIG: DDR2 128 MB"]
    qspi["AXI Quad SPI: flash"]
    uart["UART Lite"]
    intc["INTC + timers"]
  end
  bram --- mb
  mb -->|AXI| mig & qspi & uart & intc
  mb -->|AXI| bridge["axlite2wbsp bridge"]
  bridge --> wb[["Wishbone: wb_mux, 8 regions, 100 MHz"]]

  subgraph cam["wb_camera"]
    dvp["cam_dvp_rx"]
    sccb["cam_sccb"]
    enc["jpeg_enc"]
    pfifo["pixel FIFO 4 KB<br/>CPU capture read"]
  end
  subgraph esp["wb_esp_spi"]
    slave["SPI slave, quad"] --> fifo["FIFOs + CRC-32"] --> dec["JPEG decoder"] --> ds["downscale 320→128"]
  end
  subgraph cnnd["150 MHz domain"]
    cnn["wb_cnn: MobileNetV1-0.25 int8<br/>16 lanes × 8 px, 0.78 ms"]
  end
  lcdc["wb_lcd: LCD FIFO + SPI engine"]
  bio["wb_boardio, wb_sevenseg"]

  wb --- cam & esp & lcdc & bio
  wb ---|wb_cnn_cdc| cnn
  dvp ==> enc
  dvp --> pfifo
  dvp ==>|live view| lcdc
  dvp ==>|frames to CNN| ds
  ds ==>|128×128 input| cnn
```

Thick arrows are hardware data paths with no CPU per pixel. Clocks: 100 MHz
bus, 150 MHz CNN, 200 MHz DDR2, 50 MHz flash. Utilization: LUT 76%,
BRAM 133/135, DSP 230/240; WNS +0.129 ns.

## L1: ESP32 and cloud relay

```mermaid
flowchart LR
  up["Upload / video page"]
  watch["Watch page<br/>LCD view, quality slider"]
  subgraph cf["Cloudflare (prod)"]
    worker["Worker<br/>/api/camera, /api/device, /api/watch"]
    relay["CameraRelay (Durable Object)<br/>device window ≤ 12, viewer window 12, ≤ 20 viewers"]
  end
  subgraph fw["ESP32-S3 firmware (esp32s3_idf)"]
    cc["CloudCamera<br/>WSS + TLS, 32 KB TCP buffers"]
    q["Stream queue<br/>11 buffers, drop oldest"]
    web["Local page (HTTP, LittleFS)"]
    spi["SpiLink<br/>quad SPI master, mailbox"]
  end
  fpga["FPGA: wb_esp_spi"]

  up <-->|WSS| worker
  watch <-->|WSS| worker
  worker --> relay
  relay <-->|device socket| cc
  cc -->|frames to FPGA| spi
  spi ==>|camera JPEG| q ==> cc
  web <--> spi
  spi <-->|SPI| fpga
```

The keep-alive `0x048QNNNN` carries the viewer count and the JPEG quality to
the FPGA. Windows on both hops mean a slow viewer skips frames instead of
falling behind.
