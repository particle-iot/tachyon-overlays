// Copyright (c) 2026 Particle Industries, Inc.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// Tachyon backend for abctl.
//
// Replaces the EFI-variable backend (efiabctl.cpp). On Tachyon, EFI variables
// written from Linux do not survive a reboot, so the slot and trial-boot state
// lives where XBL, UEFI and Linux can all read and write it:
//
//   - which slot boots next: the UFS attribute bBootLunEn (1 = slot a, 2 = slot b)
//   - trial state: the Qualcomm trial boot info (TBI) record in the
//     recoveryinfo partition (one 4 KiB sector, record at offset 0x60)
//
// XBL counts the boot attempts of the slot under trial and switches bBootLunEn
// back when they run out. Fields of OsTrialBootStatus that have no counterpart
// here (OsUpdateType, IsSlotUpdated, HLOS/NHLOS state machines, OsIndications)
// are accepted and ignored.

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <glob.h>
#include <linux/bsg.h>
#include <scsi/sg.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "efiabctl.h"
#include "tachyonabctl.h"

namespace {

constexpr char kRecoveryInfoDev[] = "/dev/disk/by-partlabel/recoveryinfo";
constexpr char kBootLunGlob[]     = "/sys/bus/platform/devices/*.ufs/attributes/boot_lun_enabled";
constexpr char kBsgDev[]          = "/dev/bsg/ufs-bsg0";
constexpr char kBootSlotFile[]    = "/run/tachyon-slot";   // written by the initramfs
constexpr size_t   kSector    = 4096;
constexpr size_t   kTbiOffset = 0x60;
constexpr uint32_t kTbiMagic  = 0x74726269;                // same value XBL checks
constexpr uint32_t kTbiVersion = 2;

// Field order of trial_boot_info_type (QcomPkg/Include/api/boot/trial_boot_info.h).
struct Tbi {
    uint32_t magic, version, enable, max, failed, pt_restore_en, pt_restore_st,
             reserved1, image_set, edl_on_rollback, rollback_failed, crc, crc_magic;
};

struct Sector {
    uint8_t *buf = nullptr;
    Sector()  { if (posix_memalign(reinterpret_cast<void **>(&buf), kSector, kSector) != 0) buf = nullptr; }
    ~Sector() { free(buf); }
};

bool read_sector(Sector &s)
{
    if (!s.buf) return false;
    int fd = open(kRecoveryInfoDev, O_RDONLY | O_DIRECT);
    if (fd < 0) { perror("abctl: open recoveryinfo"); return false; }
    ssize_t n = pread(fd, s.buf, kSector, 0);
    close(fd);
    if (n != static_cast<ssize_t>(kSector)) { perror("abctl: read recoveryinfo"); return false; }
    return true;
}

bool write_sector(const Sector &s)
{
    int fd = open(kRecoveryInfoDev, O_WRONLY | O_DIRECT | O_SYNC);
    if (fd < 0) { perror("abctl: open recoveryinfo"); return false; }
    ssize_t n = pwrite(fd, s.buf, kSector, 0);
    int rc = fsync(fd);
    close(fd);
    if (n != static_cast<ssize_t>(kSector) || rc != 0) { perror("abctl: write recoveryinfo"); return false; }
    return true;
}

bool load_tbi(Sector &s, Tbi &t)
{
    if (!read_sector(s)) return false;
    memcpy(&t, s.buf + kTbiOffset, sizeof(t));
    return true;
}

bool store_tbi(Sector &s, const Tbi &t)
{
    memcpy(s.buf + kTbiOffset, &t, sizeof(t));
    return write_sector(s);
}

// A record without the magic is treated as "no trial"; start from a clean one.
void normalize(Tbi &t)
{
    if (t.magic != kTbiMagic) {
        memset(&t, 0, sizeof(t));
        t.magic = kTbiMagic;
        t.version = kTbiVersion;
    }
}

// bBootLunEn as the device reports it now (1 or 2), -1 on error.
int read_boot_lun()
{
    glob_t g{};
    int value = -1;
    if (glob(kBootLunGlob, 0, nullptr, &g) == 0 && g.gl_pathc > 0) {
        FILE *f = fopen(g.gl_pathv[0], "r");
        if (f) {
            unsigned int v = 0;
            if (fscanf(f, "%i", reinterpret_cast<int *>(&v)) == 1) value = static_cast<int>(v);
            fclose(f);
        }
    }
    globfree(&g);
    return value;
}

// Write bBootLunEn through the UFS BSG node: a UPIU "write attribute" query for
// attribute IDN 0x00.
bool write_boot_lun(uint32_t lun)
{
    if (lun != 1 && lun != 2) return false;

    uint8_t req[36] = {0};
    uint8_t rsp[40] = {0};
    req[0] = 0x16;                    // msgcode: UPIU_TRANSACTION_QUERY_REQ (little-endian u32)
    req[4] = 0x16;                    // UPIU header: transaction type = query request
    req[9] = 0x81;                    // query function: standard write request
    req[16] = 0x04;                   // opcode: write attribute
    req[17] = 0x00;                   // IDN: bBootLunEn
    req[24] = (lun >> 24) & 0xff;     // value, big-endian
    req[25] = (lun >> 16) & 0xff;
    req[26] = (lun >> 8) & 0xff;
    req[27] = lun & 0xff;

    struct sg_io_v4 io;
    memset(&io, 0, sizeof(io));
    io.guard = 'Q';
    io.protocol = BSG_PROTOCOL_SCSI;
    io.subprotocol = BSG_SUB_PROTOCOL_SCSI_TRANSPORT;
    io.request_len = sizeof(req);
    io.request = reinterpret_cast<uintptr_t>(req);
    io.max_response_len = sizeof(rsp);
    io.response = reinterpret_cast<uintptr_t>(rsp);
    io.timeout = 5000;

    int fd = open(kBsgDev, O_RDWR);
    if (fd < 0) { perror("abctl: open ufs-bsg"); return false; }
    int rc = ioctl(fd, SG_IO, &io);
    close(fd);
    if (rc < 0) { perror("abctl: ufs-bsg ioctl"); return false; }

    int32_t result;
    memcpy(&result, rsp, sizeof(result));
    if (io.driver_status || io.transport_status || io.device_status || result != 0 || rsp[14] != 0) {
        fprintf(stderr, "abctl: bBootLunEn write rejected (result %d, response %u)\n", result, rsp[14]);
        return false;
    }
    return read_boot_lun() == static_cast<int>(lun);
}

} // namespace

int efi_getBootSlot()
{
    FILE *f = fopen(kBootSlotFile, "r");
    if (f) {
        int c = fgetc(f);
        fclose(f);
        if (c == 'a') return 0;
        if (c == 'b') return 1;
    }
    // No initramfs marker: compare the root device with the system partitions.
    struct stat root{}, part{};
    if (stat("/", &root) == 0) {
        if (stat("/dev/disk/by-partlabel/system_a", &part) == 0 && part.st_rdev == root.st_dev) return 0;
        if (stat("/dev/disk/by-partlabel/system_b", &part) == 0 && part.st_rdev == root.st_dev) return 1;
    }
    return -1;
}

int efi_getActiveSlot()
{
    int lun = read_boot_lun();
    return (lun == 1) ? 0 : (lun == 2) ? 1 : -1;
}

int efi_getActiveStatus(unsigned int slot)
{
    int active = efi_getActiveSlot();
    if (active < 0 || slot > 1) return -1;
    return (static_cast<int>(slot) == active) ? 0 : 1;
}

int efi_setActive(unsigned int slot)
{
    if (slot > 1) { fprintf(stderr, "efi_setActive: invalid slot (%u).\n", slot); return -1; }
    Sector s; Tbi t;
    if (!load_tbi(s, t)) return -1;
    normalize(t);
    // The slot a pending trial applies to. Attempts counted for the other
    // slot do not carry over: XBL would take them as this slot's own and
    // switch back at once.
    if (t.image_set != slot) t.failed = 0;
    t.image_set = slot;
    if (!store_tbi(s, t)) return -1;
    return write_boot_lun(slot + 1) ? 0 : -1;
}

int efi_setUnbootable(unsigned int)
{
    fprintf(stderr, "abctl: set_unbootable has no counterpart on Tachyon, ignored\n");
    return 0;
}

static int get_field(uint32_t Tbi::*field)
{
    Sector s; Tbi t;
    if (!load_tbi(s, t)) return -1;
    if (t.magic != kTbiMagic) return 0;
    return static_cast<int>(t.*field);
}

static int set_field(uint32_t Tbi::*field, uint32_t value)
{
    Sector s; Tbi t;
    if (!load_tbi(s, t)) return -1;
    normalize(t);
    t.*field = value;
    return store_tbi(s, t) ? 0 : -1;
}

int efi_getTrailBootMaxCount()               { return get_field(&Tbi::max); }
int efi_setTrailBootMaxCount(uint16_t count)
{
    // A trial needs at least one attempt; XBL does not act on a count of 0.
    if (count == 0) { fprintf(stderr, "abctl: the trial boot max count must be at least 1\n"); return -1; }
    return set_field(&Tbi::max, count);
}
int efi_getTrailBootCount()                  { return get_field(&Tbi::failed); }
int efi_setTrailBootCount(uint16_t count)    { return set_field(&Tbi::failed, count); }
int efi_getTrailBootEnabled()                { return get_field(&Tbi::enable); }
int efi_setTrailBootEnabled(uint16_t value)  { return set_field(&Tbi::enable, value ? 1 : 0); }

int efi_isTrailBootSuccessful()
{
    Sector s; Tbi t;
    if (!load_tbi(s, t)) return -1;
    if (t.magic != kTbiMagic) return 0;
    return (t.enable && t.failed < t.max) ? 1 : 0;
}

// No counterpart in the trial record: accepted, not stored.
int efi_getOsUpdateType()                                { return 0; }
int efi_setOsUpdateType(uint16_t)                        { return 0; }
int efi_getIsSlotUpdate()                                { return 0; }
int efi_setIsSlotUpdate(uint16_t)                        { return 0; }
int efi_getHlosStateMachine(uint16_t &a, uint16_t &b)    { a = 0; b = 0; return 0; }
int efi_setHlosStateMachine(uint16_t, uint16_t)          { return 0; }
int efi_getNhlosStateMachine(uint16_t &a, uint16_t &b)   { a = 0; b = 0; return 0; }
int efi_setNhlosStateMachine(uint16_t, uint16_t)         { return 0; }
int efi_setOsIndications(uint64_t)                       { return 0; }
uint64_t efi_getOsIndications()                          { return 0; }
int efi_getCapsuleFailureReason()                        { return 0; }
int efi_saveEfivars()                                    { return 0; }   // the record is written synchronously

int tachyon_arm(unsigned int slot, unsigned int max_count)
{
    if (slot > 1 || max_count == 0 || max_count > 15) {
        fprintf(stderr, "abctl: arm needs slot 0|1 and a count of 1..15\n");
        return -1;
    }
    Sector s; Tbi t;
    if (!load_tbi(s, t)) return -1;
    if (t.magic == kTbiMagic && t.enable) {
        fprintf(stderr, "abctl: a trial is already armed, confirm or clear it first\n");
        return -1;
    }
    memset(&t, 0, sizeof(t));
    t.magic = kTbiMagic;
    t.version = kTbiVersion;
    t.enable = 1;
    t.max = max_count;
    t.failed = 0;
    t.image_set = slot;
    if (!store_tbi(s, t)) return -1;          // one sector write
    if (!write_boot_lun(slot + 1)) return -1; // commit point
    printf("armed trial for slot %c, %u attempts; next boot from slot %c\n", 'a' + slot, max_count, 'a' + slot);
    return 0;
}

int tachyon_confirm()
{
    Sector s; Tbi t;
    if (!load_tbi(s, t)) return -1;
    if (t.magic != kTbiMagic || !t.enable) { printf("no trial armed\n"); return 0; }
    int boot = efi_getBootSlot();
    if (boot < 0 || t.image_set != static_cast<uint32_t>(boot)) {
        printf("trial is for slot %c, running slot is %c: not confirming\n",
               t.image_set ? 'b' : 'a', boot == 0 ? 'a' : boot == 1 ? 'b' : '?');
        return 2;
    }
    t.enable = 0;
    t.failed = 0;
    if (!store_tbi(s, t)) return -1;
    printf("confirmed slot %c\n", 'a' + boot);
    return 0;
}

int tachyon_status()
{
    Sector s; Tbi t;
    int boot = efi_getBootSlot(), active = efi_getActiveSlot();
    printf("boot slot: %c  next boot slot: %c\n", boot == 0 ? 'a' : boot == 1 ? 'b' : '?',
           active == 0 ? 'a' : active == 1 ? 'b' : '?');
    if (!load_tbi(s, t)) return -1;
    if (t.magic != kTbiMagic) { printf("trial record: none (magic 0x%x)\n", t.magic); return 0; }
    printf("trial record: enable=%u max=%u count=%u slot=%c\n", t.enable, t.max, t.failed, t.image_set ? 'b' : 'a');
    if (!t.enable && t.max && t.failed >= t.max)
        printf("note: the last trial ran out of attempts, XBL switched back\n");
    return 0;
}
