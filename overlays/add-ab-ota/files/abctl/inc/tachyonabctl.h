// Copyright (c) 2026 Particle Industries, Inc.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// Tachyon additions to abctl: one-step arm / confirm on top of the
// recoveryinfo backend (see src/tachyonabctl.cpp).
#pragma once

// Arm a trial for <slot> (0 = a, 1 = b) with <max_count> boot attempts and make
// it the slot for the next boot. The whole trial record is written in one
// sector write, bBootLunEn is switched last (the commit point).
int tachyon_arm(unsigned int slot, unsigned int max_count);

// Confirm the running slot: trial off, attempt count 0, in one sector write.
// Returns 0 when confirmed or nothing was armed, 2 when the armed trial is for
// the other slot, -1 on error.
int tachyon_confirm();

// Print boot slot, next-boot slot and the trial record.
int tachyon_status();
