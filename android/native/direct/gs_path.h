/* SPDX-License-Identifier: Apache-2.0
 * Copyright 2026 S2Arm contributors */
#pragma once

/* GS path decision for the direct Vulkan backend (#1482).
 *
 * hw_geometry_shader is the device's feature bit
 * (VkPhysicalDeviceFeatures.geometryShader). Returns 1 when geometry
 * shaders and occlusion queries are safe together (the capprobe
 * verdict, #1456: Mali-G710 r32p1 loses the device on that pair),
 * 0 otherwise. Since #3033 geometryShader itself is enabled whenever
 * the device has it; this verdict only decides whether the backend
 * ends an active occlusion query before a draw with a geometry stage
 * (that query then reads as visible). *reason receives a static short
 * string naming the deciding factor.
 *
 * One positive log line is emitted per call —
 * "graphics GS+occlusion: safe|unsafe reason=<why>".
 *
 * debug.s2a.gs_path={compute|hardware} forces the leg, behind both
 * debug gates (native/debug_gate.h: Debug build's
 * S2A_ANDROID_DEBUG_ENV + the debug.s2a.debug_env=1 property), so it
 * is inert in player builds and cannot be set by ordinary apps.
 *
 * Weak: host link units that do not link this provider see a NULL
 * symbol — "no decision established" — which is the same safe
 * direction as an absent verdict: geometryShader stays off. This keeps
 * probes that link only vk_device.c (the on-device scripts under
 * android/tools) linkable, matching the weak
 * s2a_capprobe_gs_occ_state contract in capprobe.h. */
int s2a_vk_gs_path(int hw_geometry_shader, const char **reason) __attribute__((weak));
