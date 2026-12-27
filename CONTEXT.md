# ReplicantDragoon — Product & Runtime Context

This document defines the product and custody boundaries for the native port of
*Panzer Dragoon Orta* (Original Xbox, USA, XDK 4928).

- **Host shell**: The distributable, ROM-free Windows, macOS, or Linux binary
  package containing the native runtime, GPU/CPU hardware probe, and BYOD
  builder tooling.
- **Game import**: The local extraction and SHA-256 verification of a
  user-owned retail *Panzer Dragoon Orta* XISO into `private/`.
- **Private game payload**: Locally lifted C sources (`16,831` functions across
  `17` chunks, `2,395,185` lines) and extracted disc files that never leave the
  user's machine.
- **Presentation modernization**: High-resolution internal scaling (`1×–8×`),
  hardware MSAA (`2×/4×/8×`), true `16:9` / `16:10` / ultrawide frustum
  expansion, persistent shader caching, and 60 FPS async rendering on Metal,
  Direct3D 11, and Vulkan.
