/* Regular-file regression for the fdisk -> GPT writer boundary. */
#include "pm_image.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "line %d: %s: %s\n", __LINE__, #x, err); goto done; } } while (0)

int main(void)
{
    char path[] = "/tmp/pm-resize-gpt-XXXXXXXX";
    char err[512] = "";
    const char *custom = "12345678-1234-4321-8765-0123456789AB";
    const uint64_t mib = 1048576;
    PmDisk disk, before, after;
    PmDiskList list;
    PmPartition *p;
    unsigned char byte, bad;
    int fd = -1, rc = 1;
    size_t i;
    memset(&disk, 0, sizeof disk);
    memset(&before, 0, sizeof before);
    memset(&after, 0, sizeof after);
    pm_disklist_init(&list);
    fd = mkstemp(path);
    REQUIRE(fd >= 0);
    REQUIRE(ftruncate(fd, 128 * mib) == 0);
    REQUIRE(pm_image_init(path, PM_SCHEME_GPT, &disk, err, sizeof err) == 0);
    for (i = 0; i < 2; i++) {
        p = pm_disk_add_part(&disk, PM_KIND_GPT);
        REQUIRE(p != NULL);
        p->index = i ? 7 : 3; /* sparse, non-first GPT slots */
        snprintf(p->id, sizeof p->id, "GPT %llu", (unsigned long long)p->index);
        snprintf(p->type, sizeof p->type, "%s", i ? "Custom" : "Linux filesystem");
        if (i) snprintf(p->type_guid, sizeof p->type_guid, "%s", custom);
        p->sector_size = 512;
        p->start_known = p->size_known = 1;
        p->start = (i ? 64 : 1) * mib;
        p->size = 32 * mib;
    }
    REQUIRE(pm_image_write_fd(fd, &disk, disk.size, err, sizeof err) == 0);
    REQUIRE(pm_image_load(path, &list, err, sizeof err) == 0);
    before.sector_size = 512;
    REQUIRE(pm_parse_fdisk(
        "Disk: vnd0 Usable LBA: 34 to 262110 [262144 Sectors]\n"
        " 2: Linux files* [ 2048: 65536 ]\n"
        " 6: Unknown [ 131072: 65536 ]\n", &before, err, sizeof err) == 2);
    REQUIRE(before.parts[0].index == 3 && before.parts[1].index == 7);
    REQUIRE(pm_disk_clone(&after, &before) == 0);
    before.parts[0].index--;
    REQUIRE(pm_image_gpt_metadata_fd(fd, &before, &after, err, sizeof err) != 0);
    before.parts[0].index++;
    before.parts[0].size -= 512;
    REQUIRE(pm_image_gpt_metadata_fd(fd, &before, &after, err, sizeof err) != 0);
    before.parts[0].size += 512;
    snprintf(before.parts[0].type_guid, sizeof before.parts[0].type_guid, "%s", custom);
    REQUIRE(pm_image_gpt_metadata_fd(fd, &before, &after, err, sizeof err) != 0);
    strlcpy(before.parts[0].type_guid, list.disks[0].parts[0].type_guid, sizeof before.parts[0].type_guid);
    REQUIRE(pread(fd, &byte, 1, 512 + 16) == 1);
    bad = byte ^ 1;
    REQUIRE(pwrite(fd, &bad, 1, 512 + 16) == 1);
    REQUIRE(pm_image_gpt_metadata_fd(fd, &before, &after, err, sizeof err) != 0);
    REQUIRE(pwrite(fd, &byte, 1, 512 + 16) == 1);
    REQUIRE(pm_image_gpt_metadata_fd(fd, &before, &after, err, sizeof err) == 0);
    REQUIRE(after.parts[0].index == 3 && after.parts[1].index == 7);
    REQUIRE(strcmp(after.gpt_disk_guid, list.disks[0].gpt_disk_guid) == 0);
    for (i = 0; i < 2; i++) {
        REQUIRE(strcmp(after.parts[i].type_guid, list.disks[0].parts[i].type_guid) == 0);
        REQUIRE(strcmp(after.parts[i].unique_guid, list.disks[0].parts[i].unique_guid) == 0);
    }
    after.parts[0].size = 16 * mib;
    after.parts[1].start = 80 * mib;
    REQUIRE(pm_image_write_fd(fd, &after, after.size, err, sizeof err) == 0);
    REQUIRE(pm_image_integrity_fd(fd, after.size, err, sizeof err) == 0);
    pm_disklist_clear(&list);
    REQUIRE(pm_image_load(path, &list, err, sizeof err) == 0);
    REQUIRE(list.disks[0].parts[0].size == 16 * mib);
    REQUIRE(list.disks[0].parts[0].index == 3 && list.disks[0].parts[1].index == 7);
    REQUIRE(strcmp(list.disks[0].parts[1].type_guid, custom) == 0);
    REQUIRE(strcmp(list.disks[0].gpt_disk_guid, after.gpt_disk_guid) == 0);
    for (i = 0; i < 2; i++)
        REQUIRE(strcmp(list.disks[0].parts[i].unique_guid, after.parts[i].unique_guid) == 0);
    REQUIRE(list.disks[0].parts[1].start == 80 * mib);
    /* Reusing an identical range after DELETE must not inherit its GUID. */
    after.parts[0].unique_guid[0] = 0;
    REQUIRE(pm_image_write_fd(fd, &after, after.size, err, sizeof err) == 0);
    strlcpy(before.parts[0].unique_guid, list.disks[0].parts[0].unique_guid,
        sizeof before.parts[0].unique_guid);
    pm_disklist_clear(&list);
    REQUIRE(pm_image_load(path, &list, err, sizeof err) == 0);
    REQUIRE(strcmp(before.parts[0].unique_guid, list.disks[0].parts[0].unique_guid));
    REQUIRE(!strcmp(after.parts[1].unique_guid, list.disks[0].parts[1].unique_guid));
    puts("RESIZE_GPT PASS: fdisk, move, slot reuse, shrink, GUIDs, sparse slots, custom type, stale geometry, mismatched GUID, CRC rejection");
    rc = 0;
done:
    if (fd >= 0) close(fd);
    unlink(path);
    pm_disk_free(&disk);
    pm_disk_free(&before);
    pm_disk_free(&after);
    pm_disklist_clear(&list);
    return rc;
}
