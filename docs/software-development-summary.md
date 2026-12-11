# Software CNN development: conversation summary

This document summarizes the requests and decisions in this chat that shaped
the software implementation. It is a decision history, rather than a verbatim
transcript. The repository now supports one model: MobileNetV1-0.25 with integer
deployment for bird, cat, dog, and horse classification.

## 1. Original goal and constraints

You requested a Python/Keras 2D CNN that identifies common animals, alongside
a plan for a matching SystemVerilog implementation. This repository is intended
to become a submodule of
[ECE544_Final_Project](https://github.com/CaseyRasor/ECE544_Final_Project).

The intended hardware target is a Nexys A7. Software needed to produce weights
and reference results suitable for a hardware engine connected to the parent's
Wishbone bus. The proposed application flow is to write an image to memory,
request classification, and receive a completion signal or interrupt.

These requirements made model size, arithmetic, reproducible preprocessing,
and exportable intermediate results part of the software design from the start.

## 2. Training longer and learning the training controls

You asked whether additional training could improve accuracy, how to train the
model yourself, and what batch size means. You also asked about running until
you cancel or until accuracy stops improving, and whether kernel size helps.

The resulting training workflow includes:

- Configurable epochs, batch size, and learning rates.
- Validation-based checkpoint selection and early stopping on a plateau.
- Learning-rate reduction when progress stalls.
- An epoch count of zero to remove the practical epoch limit for a phase.
- Graceful Ctrl+C handling and continuation from a saved training checkpoint.
- Bash commands for training, evaluation, and prediction.

More epochs can improve a model while validation performance improves; they can
also overfit. Batch size is the number of examples processed before an optimizer
update. Kernel size changes the spatial neighborhood a convolution processes,
but also changes compute, parameters, and the architecture that hardware must
implement. It was not treated as a guaranteed accuracy improvement.

## 3. Exploring larger images

You asked whether larger source images would help and agreed to try that
experiment. You explicitly approved STL-10 with bird, cat, deer, dog, horse,
and monkey; monkey replaced the earlier frog category in that experiment.

This explored a dataset with native 96x96 images and different input resolutions.
The important distinction is that higher-resolution source images can contain
additional visual detail, whereas enlarging a small image cannot recover detail
that was never present. This experiment was later superseded when you chose to
return to CIFAR and narrow the categories.

## 4. Setting an accuracy goal and reducing the categories

You asked for research into approaches with high training and validation
accuracy, stating that accuracy above 80% would be desirable. You then asked
whether fewer animal categories would help and chose:

> “lets go back to the cifar set and do birds, cats, dogs, and horses only”

The current dataset is therefore the corresponding four-class subset of
CIFAR-10. Output IDs are fixed as `bird=0`, `cat=1`, `dog=2`, `horse=3`.
The supplied run uses 18,000 training, 2,000 validation, and 4,000 test images,
with seed 42. The loader preserves the selected checkpoint's split membership.
Test images are excluded from training and quantization calibration.

## 5. Choosing a small pretrained MobileNet

You asked whether a better CNN was small enough to reuse its architecture and
weights, then chose MobileNet with a width multiplier of 0.25. You also asked
whether this still qualifies as a 2D CNN: it does.

The implementation uses **MobileNetV1-0.25** initialized from an official
ImageNet-pretrained Keras backbone. Its original classifier is omitted and a
four-output classifier is trained for the chosen animals. Pretraining provides
a useful starting point; the final animal classifier is fine-tuned rather than
simply copying an unchanged ImageNet classifier.

The current input is 64x64 RGB, resized from CIFAR's native 32x32 images using
PIL bilinear interpolation. The official 128px pretrained checkpoint supplies
convolution and BatchNorm weights that can be reused at this spatial size.
Classifier warmup precedes convolution fine-tuning, with BatchNorm statistics
frozen and horizontal-flip augmentation during training.

## 6. Selecting integer deployment

You asked how floating-point inference compares with integer inference in FPGA
resource use, then asked what “int8 multiply with int32 accumulate” means and
how much fabric it might require. You chose to keep the integer approach and
requested removal of the older alternatives.

The resulting deployment uses int8 convolution weights and internal activations,
with int32 biases and accumulation. The external TFLite input is uint8, and the
final four scores are int8. Integer requantization rescales accumulated values
between layers. The exporter folds BatchNorm into convolution constants and
records per-channel quantization metadata.

Keras training still uses floating point. Its `.keras` checkpoint is retained
for continued training and re-export, while evaluation and prediction use the
integer bundle without loading that checkpoint. Integer deployment and floating
training are stages of the same supported model.

## 7. How MobileNet differs from a conventional 2D CNN

A conventional convolution jointly processes a spatial neighborhood and mixes
all input channels to produce each output channel. MobileNetV1 replaces most
such convolutions with two operations:

1. **Depthwise 3x3 convolution:** applies a separate spatial filter to each input
   channel, without mixing channels.
2. **Pointwise 1x1 convolution:** mixes those channel results to produce the
   desired number of output channels.

For kernel width `K`, input channels `M`, and output channels `N`, ignoring
biases, a conventional layer uses `K*K*M*N` weights and that many MACs per output
position. A depthwise-plus-pointwise pair uses `K*K*M + M*N`. For a 3x3 layer
with 32 input and 64 output channels, that is 18,432 versus 2,336: approximately
7.9 times fewer weights and MACs for this illustrative replacement. This is
not a measured whole-network or FPGA speedup.

The **0.25 width multiplier** also reduces the backbone's channel counts to
roughly one quarter of full-width MobileNet. Pointwise compute generally scales
with both input and output channel counts, so narrowing has a large effect.
Depthwise operations, the input layer, and the four-class head do not all scale
the same way. A narrower model can sacrifice accuracy; ImageNet initialization
and fine-tuning help make the selected model useful for this task.

Depthwise separation, width reduction, pretrained initialization, and int8
quantization are distinct choices. MobileNet is a 2D CNN architecture;
quantization is its selected deployment arithmetic.

## 8. Current software deliverables and verified results

- One supported architecture and class order, with a unified
  `python -m animal_cnn` training/evaluation/prediction CLI.
- A resumable Keras training checkpoint and training histories/metadata.
- A full-integer TFLite reference, aligned binary constants, tensor/operator
  manifest, checksums, and intermediate golden vectors for future RTL checking.
- Integer validation accuracy of **81.65%** on 2,000 images and integer test
  accuracy of **82.05%** on 4,000 images for the supplied model.
- **3,329,536 MACs per image**, a **219,592-byte** constant payload, and a largest
  activation of **16,384 bytes**.
- Nine passing software tests at cleanup, including training/resume paths,
  integer export/inference, bundle integrity, and dataset split preservation.

The older CNN variants, STL experiments, and their supporting public code and
documentation were removed at your request. Hardware remains planned: software
exports do not yet include the executable hardware configuration compiler, and
no SystemVerilog CNN implementation or FPGA fit has been established.

## Current reference documents

- [Training commands and controls](training-guide.md)
- [Model architecture and exported bundle](mobilenet.md)
- [Integer arithmetic contract](numeric-contract.md)
- [Measured software validation](validation.md)
- [Wishbone/FPGA hardware implementation plan](hardware-plan.md)
