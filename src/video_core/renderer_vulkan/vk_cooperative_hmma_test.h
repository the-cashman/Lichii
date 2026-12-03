// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Vulkan {

class Device;

/// Runs the HMMA.16816.F16 cooperative matrix lowering once on known matrices and compares every
/// lane's result. Vulkan leaves the per-lane order of a cooperative matrix's elements to the driver
/// and the lowering relies on it, so a driver with another order keeps the shader emulation.
[[nodiscard]] bool TestCooperativeHmma(const Device& device);

/// Runs the 8x8 tile lowering of HMMA.16816.F16 on matrices whose sums need rounding, and compares
/// every result with Ampere's: fp32 sums of each 8 products, rounded to fp16 once per 8. Also logs
/// how many results differ from the software helper's on random halves.
[[nodiscard]] bool TestCooperativeHmmaTiles(const Device& device);

} // namespace Vulkan
