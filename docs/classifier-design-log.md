# Animal classifier design log 12/4 early morning

This log records the design decisions from the model and FPGA discussion through December 4, 2026. It distinguishes decisions made in the chat from later work recorded by the team.

## Training data and model selection

### Increase input resolution and keep MobileNetV1-0.25

The original classifier used 32×32 CIFAR-10 photos resized to 64×64. The ImageNet checkpoint supplied initial weights for transfer learning. Its input resolution did not change the resolution of the CIFAR source images.

We considered increasing the MobileNet width multiplier to 0.5 or 1.0, increasing the input to 128×128, or doing both. We kept the 0.25 multiplier, which scales the backbone's channel counts, and compared resolutions with better source images first. This tested whether retaining more image detail helped while keeping the channel counts and the FPGA's model structure familiar.

We used paired 64×64 and 128×128 inputs derived from 320×320 animal crops. When source images were larger, we cropped and resized to 320×320 before applying the same preprocessing as the upload path. On the shared 800-photo test split, the original CIFAR-trained model got 536 correct. The first animal-photo models got 613 at 64×64 and 707 at 128×128. With the expanded training set, the models got 660 and 735 respectively. This led us to continue with 128×128. The comparison with the CIFAR checkpoint also changes the training data, while the paired 64×64 and 128×128 results give a cleaner comparison of resolution. [Initial comparison](../build/animal-photo-training/comparison.json) · [Expanded comparison](../build/animal-photo-training-expanded/comparison.json)

### Screen the added photos before committing to a larger dataset

The full 24,000-photo training set was a superset of the 16,000-photo set. It scored 733/800 on the shared test, compared with 735/800 for the earlier 16,000-photo model. We kept the original set as the base and screened the extra 8,000 photos instead of assuming the larger set would help.

We divided each class's additions into eight groups, tried combinations of three groups per class, and used validation results to choose additions. We then ran longer matched control and pruned trainings to check whether the screening result held. The pruned set retained 3,000 additions for 19,000 training photos, with 4,750 per class. The fixed validation and test splits contained 400 and 800 photos respectively. In the seed 42 confirmation, the matched 16,000-photo control and the pruned model each scored 740/800. The screening produced a candidate dataset, with mixed evidence of a gain over an equally trained control. [Group selection](../build/animal-photo-group-screen/selection.json) · [Seed 42 confirmation](../build/animal-photo-group-screen/confirmation-seed-42/pruned/comparison.json)

### Keep the deployed checkpoint and continue seed experiments separately

Seed 2026 led the original int8 validation ranking at 370/400. Seed 7 got 369/400 on validation and 746/800 on the held-out test, with 88.0% dog recall. We used seed 7 for the FPGA port. We also tested averaging the seed 7 and 2026 weights. The averaged checkpoint got 367/400 on validation and 83.0% dog recall on that split, so we kept the individual checkpoint.

For the goal of exceeding 90% recall on both cats and dogs, seed 31415 was the closest result discussed. It got 90.0% cat recall and 93.0% dog recall on the test split. The additional seeds 67 and 544 used longer fine-tuning patience and stopped after 25 and 20 epochs. They scored 91.5%/86.0% and 89.0%/84.0% on cats/dogs, respectively. The original checkpoints were kept throughout. [Seed 7 test](../build/animal-photo-pruned-full-7/comparison.json) · [Averaged checkpoint validation](../build/animal-photo-pruned-average-7-2026/validation.json) · [Seed 67 test](../build/animal-photo-pruned-67-544/seed-67/comparison.json) · [Seed 544 test](../build/animal-photo-pruned-67-544/seed-544/comparison.json)

## FPGA port and inference speed

### Preserve the streaming datapath while porting the model

The first 128×128 port retained Casey Rasor's eight MAC lanes, pipelined weight reads and requantization, and the dedicated 150 MHz CNN clock. It widened the image and activation buffers, imported the seed 7 weights, and updated pooling to match the exported model's 4×4 global average. We updated both the FPGA downscaler and MicroBlaze fallback to use the same 320×320-to-128×128 area filter as training. The port kept RGB565 and RGB888 upload modes.

We used byte-for-byte tensor agreement with TFLite as the acceptance check. Five input fixtures matched at every layer, and one held-out photo per class also matched through the simulated RGB565 downscaler and clock crossing. The routed DDR2 design used 111 of 135 BRAM tiles and met timing with +0.332 ns setup slack. We exported the matching bitstream and Vitis handoff. [CNN simulation](../build/fpga128/sim/core/xsim.log) · [Full input-path simulation](../build/fpga-e2e/xsim.log) · [Timing report](../build/fpga128/impl/timing_summary.rpt)

The eight-lane port took 1,678,363 cycles, or 11.19 ms at 150 MHz, compared with 420,695 cycles and 2.80 ms for the 64×64 design. Doubling both spatial dimensions produced about four times as many convolution positions. The CNN pipeline kept the same clock and lane count.

### Increase parallel work without changing the trained graph

We discussed 16 and 32 output-channel MAC lanes as ways to reuse the same model and weights. Wider issue requires more weight and activation bandwidth and enough requantization throughput to retire the results. The early layers also have fewer output channels than the proposed lane counts. At 150 MHz the cycle estimates were about 6.1 ms for 16 lanes and 3.7–3.9 ms for 32 lanes. The 32-lane implementation attempt in this chat was paused before verification.

The team subsequently documented a different accelerator with 16 channel lanes processing eight pixel positions in parallel. That build simulated at 116,974 cycles, about 0.78 ms at 150 MHz. Keep that result distinct from the earlier 32-lane estimate and the first 128×128 port. [Current accelerator in the project README](../README.md)

### Pair the firmware with the matching hardware

When a teammate reported a display problem, the Vitis launcher still pointed at the older bitstream. We redirected it to the 128×128 output, built a matching MicroBlaze ELF, and documented the expected CNN4 startup ID as a compatibility check. The seven-segment display reports CNN and receive times. The LCD reports the predicted class and PASS/FAIL. [Vitis launcher](../ddr2_test/_ide/launch.json)

## Color precision and JPEG transport

### Evaluate native RGB565 before changing hardware memory

The deployed checkpoint was trained on RGB565 converted to 8 bits per channel before the area resize. Expansion repeats existing bits, while averaging can create intermediate shades. The native experiment instead rounded the area resize directly to 5/6/5-bit channel levels and normalized from those ranges. Both models use the same three-channel MobileNet graph with int8 inference.

On seeds 7, 2026, 31415, and 917, the native model averaged 92.72% test accuracy, compared with 92.88% for the matched expanded-RGB checkpoints. The best native checkpoint reached 93.00%. We kept the deployed seed 7 model. Packing the CNN input as RGB565 would be a separate RTL change that could save 16 KiB, or roughly four BRAM tiles, by unpacking and quantizing on read. The convolution workload would be the same, so the memory saving alone would have little effect on inference time. [Native RGB565 results](../build/animal-photo-rgb565-experiment/summary.csv)

### Test JPEG accuracy before changing the SPI format

We encoded the same 800 held-out 320×320 crops with Pillow baseline JPEG and 4:2:0 chroma subsampling at quality 95, 85, 70, 50, and 30. Pillow decoded them to RGB before the existing input preprocessing. On the deployed RGB565 path, quality 95 averaged 44.0 KiB and retained 746/800 correct. Quality 70 averaged 16.6 KiB with 745/800 correct. Quality 30 averaged 9.1 KiB with 734/800 correct. The same model with true RGB888 uploads and the separate native RGB565 model were evaluated on the same photos.

The original uploader decoded files before SPI and sent 200 KiB of raw RGB565 or 300 KiB of raw RGB888 for every 320×320 frame. Sending the quality-95 JPEG itself would reduce those payloads by about 78% and 85% respectively. At the previously measured SPI throughput, the estimated quality-95 transfer was roughly 5–6 ms, leaving about 19 ms of savings versus raw RGB565 for any added processing on the critical path. [Expanded RGB565 JPEG results](../build/jpeg-accuracy-experiment/comparison.json) · [True RGB888 JPEG results](../build/jpeg-accuracy-experiment/rgb888-upload-comparison.json) · [Native RGB565 JPEG results](../build/jpeg-accuracy-experiment/native-rgb565-comparison.json)

### Keep one baseline decoder for the quality range

The proposed transport used 320×320 baseline JPEG with 4:2:0 chroma subsampling. The decoder reads each file's tables, so the same decoder handles quality 95 and 30. We discussed MicroBlaze software decoding for lower fabric use and a pipelined FPGA decoder to overlap receive, reconstruction, and resize. The FPGA route needs buffering to turn JPEG block output into raster order. The comparison that mattered was elapsed time from the start of SPI receive to CNN START. [JPEG standard](https://www.w3.org/Graphics/JPEG/itu-t81)

The later team log records the choice to keep JPEG alongside raw uploads, default to quality 95, and decode JPEG in FPGA hardware. It reports **3.3–11 ms JPEG receive time** on the board, depending on quality, versus about 25 ms for raw RGB565. To make routing practical, the team replaced AXI SmartConnect with classic AXI Interconnects and removed the unused AXI GPIO. The resulting build used 45,934 LUTs, 127 of 135 BRAM tiles, and 230 of 240 DSPs, with +0.006 ns setup slack. Those are results for the later integrated design. The Pillow experiment measured software inference accuracy and did not measure board accuracy with the hardware decoder. [Team integration log](session-log-2026-12-03-evening.md)

## Repository decisions

Model-specific dataset tools, training code, exports, generated weight ROMs, and CNN tests belong in `Verilog-MobileNet`. The main repo owns the system bitstream build, upload path, MicroBlaze firmware, and integration tests. The model commit goes in first so the parent repo can point to a revision teammates can fetch. The new experiment outputs were kept separate from the original checkpoints.
