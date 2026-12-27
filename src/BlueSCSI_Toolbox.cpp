/**
 * Copyright (C) 2023-2026 Eric Helgeson
 *
 * This file is part of BlueSCSI
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version. 
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details. 
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
**/
#include "BlueSCSI_Toolbox.h"
#include "BlueSCSI_disk.h"
#include "BlueSCSI_cdrom.h"
#include "BlueSCSI_log.h"
#include "BlueSCSI_sjis.h"
#include <minIni.h>
#include <SdFat.h>
extern "C" {
#include <bluescsi_toolbox.h>
#include <scsi2sd_time.h>
#include <sd.h>
#include <mode.h>
}

extern "C" int8_t scsiToolboxEnabled()
{
    static int8_t enabled = -1;
    if (enabled == -1)
    {
        enabled = ini_getbool("SCSI", "EnableToolbox", 1, CONFIGFILE);
        if (!enabled)
            logmsg("-- EnableToolbox = No");
        dbgmsg("BlueSCSI Toolbox enabled = ", enabled == 1 ? "enabled" : "disabled");
    }
    return enabled == 1;
}


static int getToolBoxSharedDir(char * dir_name);

static char g_toolbox_dir_override[MAX_FILE_PATH];

static void getEffectiveDir(char *dir_name)
{
    if (g_toolbox_dir_override[0] != '\0')
    {
        strncpy(dir_name, g_toolbox_dir_override, MAX_FILE_PATH - 1);
        dir_name[MAX_FILE_PATH - 1] = '\0';
    }
    else
    {
        getToolBoxSharedDir(dir_name);
    }
}

#ifdef UNIT_TEST
char* toolbox_get_dir_override(void)
{
    return g_toolbox_dir_override;
}

void toolbox_get_effective_dir(char *dir_name)
{
    getEffectiveDir(dir_name);
}
#endif

// ToolboxCharset = SJIS: names go to the host as Shift_JIS. Otherwise non-ASCII characters become '?'
static bool toolboxIsSJIS()
{
    static int8_t sjis = -1;
    if (sjis == -1)
    {
        char charset[8] = {0};
        ini_gets("SCSI", "ToolboxCharset", "", charset, sizeof(charset), CONFIGFILE);
        sjis = strcasecmp(charset, "SJIS") == 0;
        if (sjis)
            logmsg("-- ToolboxCharset = SJIS");
    }
    return sjis == 1;
}

// SdFat gives names in UTF-8. Exceeding MAX_PATH_UTF8 is treated like any other name that can not be read.
#define MAX_PATH_UTF8 256
static char g_toolbox_utf8[MAX_PATH_UTF8];

// Name of a file as the host sees it, up to MAX_MAC_PATH bytes. Empty if the file is not to be listed.
static void toolboxGetName(FsFile &file, char name[MAX_MAC_PATH + 1])
{
    size_t len = file.getName(g_toolbox_utf8, sizeof(g_toolbox_utf8));
    if (!is_utf8(g_toolbox_utf8))
    {
        // A short (8.3) name without a long one: bytes in the character set of the system that wrote it
        strlcpy(name, g_toolbox_utf8, MAX_MAC_PATH + 1);
        return;
    }
    if (toolboxIsSJIS())
    {
        utf8_to_sjis(name, MAX_MAC_PATH + 1, g_toolbox_utf8);
        return;
    }
    size_t n = 0;   // UTF-16 units, one '?' for each that is not ASCII
    for (size_t i = 0; i < len; i++)
    {
        uint8_t c = g_toolbox_utf8[i];
        if ((c & 0xC0) == 0x80) continue;
        for (int units = c >= 0xF0 ? 2 : 1; units > 0; units--, n++)
        {
            if (n < MAX_MAC_PATH) name[n] = c < 0x7F ? c : '?';
        }
    }
    if (n >= MAX_FILE_PATH) n = 0;
    name[n < MAX_MAC_PATH ? n : MAX_MAC_PATH] = '\0';
}

// The directory to open on the SD card, in UTF-8. dir_name is what the host sees.
// Every part that is not plain ASCII is looked up by its name as listed, so that a name the host got
// from us always leads back to its directory, also when it has characters that Shift_JIS does not have.
// The result is kept for the reads that follow; refresh looks at the card again.
static const char *toolboxRealDir(const char *dir_name, bool refresh = false)
{
    static char host_dir[MAX_FILE_PATH];
    static char real_dir[MAX_PATH_UTF8];

    if (!toolboxIsSJIS())
        return dir_name;
    if (g_toolbox_dir_override[0] == '\0')
    {
        ini_gets("SCSI", "ToolBoxSharedDir", "/shared", real_dir, sizeof(real_dir), CONFIGFILE);
        host_dir[0] = '\0';
        return real_dir;
    }
    if (!refresh && strcmp(host_dir, dir_name) == 0)
        return real_dir;

    size_t n = 0;
    const char *p = dir_name;
    real_dir[0] = '\0';
    while (*p)
    {
        while (*p == '/') p++;
        if (*p == '\0') break;
        char part[MAX_FILE_PATH];
        size_t len = 0;
        bool ascii = true;
        for (; *p && *p != '/'; p++)
        {
            if ((uint8_t)*p >= 0x80 || *p == '?') ascii = false;
            part[len++] = *p;
        }
        part[len] = '\0';

        const char *found = ascii ? part : NULL;
        FsFile dir;
        if (!ascii && dir.open(n ? real_dir : "/"))
        {
            FsFile file;
            char name[MAX_MAC_PATH + 1];
            while (!found && file.openNext(&dir, O_RDONLY))
            {
                if (file.isDirectory())
                {
                    toolboxGetName(file, name);
                    if (strcmp(name, part) == 0) found = g_toolbox_utf8;
                }
                file.close();
            }
        }
        size_t found_len = found ? strlen(found) : 0;
        if (!found || n + 1 + found_len >= sizeof(real_dir))
        {
            dbgmsg("TOOLBOX: no such directory: '", dir_name, "'");
            host_dir[0] = '\0';
            real_dir[0] = '\0';     // does not open
            return real_dir;
        }
        real_dir[n++] = '/';
        memcpy(real_dir + n, found, found_len + 1);
        n += found_len;
    }
    if (n == 0) strcpy(real_dir, "/");
    strcpy(host_dir, dir_name);
    return real_dir;
}

static bool toolboxFilenameValid(const char* name, const bool isCD = false)
{
    if(strlen(name) == 0)
    {
        dbgmsg("toolbox: Ignoring filename empty file name");
        return false;
    }
    if(name[0] == '.')
    {
        dbgmsg("toolbox: Ignoring hidden file ", name);
        return false;
    }
    if (isCD)
    {
      return scsiDiskFilenameValid(name);
    }
    return true;
}

static void doCountFiles(const char * dir_name, bool isCD = false)
{
    FsFile dir;
    FsFile file;
    char name[MAX_MAC_PATH + 1] = {0};
    if (!dir.open(dir_name)) {
        if (!isCD && (!SD.mkdir(dir_name) || !dir.open(dir_name))) {
            logmsg("ERROR: Could not open or create BlueSCSI Toolbox shared dir: ", dir_name);
            scsiDev.status = CHECK_CONDITION;
            scsiDev.target->sense.code = ILLEGAL_REQUEST;
            scsiDev.phase = STATUS;
            return;
        }
    }
    dir.rewindDirectory();
    uint8_t file_count = 0;
    while (file.openNext(&dir, O_RDONLY))
    {
        if(file.getError() > 0)
        {
            file.close();
            break;
        }
        bool isDir = file.isDirectory();
        toolboxGetName(file, name);
        file.close();
        if (isCD && isDir)
            continue;
        dbgmsg("TOOLBOX COUNT FILES: truncated filename is '", name, "'");
        // only count valid files.
        if(toolboxFilenameValid(name, isCD))
        {
            file_count = file_count + 1;
            if(file_count > MAX_FILE_LISTING_FILES) {
                scsiDev.status = CHECK_CONDITION;
                scsiDev.target->sense.code = ILLEGAL_REQUEST;
                scsiDev.target->sense.asc = OPEN_RETRO_SCSI_TOO_MANY_FILES;
                scsiDev.phase = STATUS;
                dir.close();
                return;
            }
        }
  }
  scsiDev.data[0] = file_count;
  scsiDev.dataLen = sizeof(file_count);
  scsiDev.phase = DATA_IN;
}

static void onListFiles(const char * dir_name, bool isCD = false) {
    FsFile dir;
    FsFile file;

    memset(scsiDev.data, 0, ENTRY_SIZE * (MAX_FILE_LISTING_FILES + 1));
    char name[MAX_MAC_PATH + 1] = {0};
    uint8_t index = 0;
    uint8_t file_entry[ENTRY_SIZE] = {0};

    if (!dir.open(dir_name)) {
        if (!isCD && (!SD.mkdir(dir_name) || !dir.open(dir_name))) {
            logmsg("ERROR: Could not open or create BlueSCSI Toolbox shared dir: ", dir_name);
            scsiDev.status = CHECK_CONDITION;
            scsiDev.target->sense.code = ILLEGAL_REQUEST;
            scsiDev.phase = STATUS;
            return;
        }
    }
    dir.rewindDirectory();
    while (file.openNext(&dir, O_RDONLY))
    {   
        memset(name, 0, sizeof(name));
        // get base information
        uint8_t isDir = file.isDirectory() ? 0x00 : 0x01;
        toolboxGetName(file, name);
        uint64_t size = file.fileSize();
        file.close();
        // validate file is allowed for this listing
        if (!toolboxFilenameValid(name, isCD))
            continue;
        if (isCD && isDir == 0x00)
            continue;
        dbgmsg("TOOLBOX LIST FILES: truncated filename is '", name, "'");
        // fill output buffer
        file_entry[0] = index;
        file_entry[1] = isDir;
        for(int i = 0; i < MAX_MAC_PATH + 1 ; i++) {
            file_entry[i + 2] = name[i];   // bytes 2 - 34
        }
        file_entry[35] = (size >> 32) & 0xff;
        file_entry[36] = (size >> 24) & 0xff;
        file_entry[37] = (size >> 16) & 0xff;
        file_entry[38] = (size >> 8) & 0xff;
        file_entry[39] = (size) & 0xff;
        // send to SCSI output buffer
        memcpy(&(scsiDev.data[ENTRY_SIZE * index]), file_entry, ENTRY_SIZE);
        // increment index
        index = index + 1;
        if (index >= MAX_FILE_LISTING_FILES) break;
    }
    dir.close();

    scsiDev.dataLen = ENTRY_SIZE * index;
    scsiDev.phase = DATA_IN;
    dbgmsg("TOOLBOX LIST FILES: returning ", index, " files for size ", scsiDev.dataLen);
}

static FsFile get_file_from_index(uint8_t index, const char * dir_name, bool isCD = false)
{
    FsFile dir;
    FsFile file_test;
    char name[MAX_MAC_PATH + 1] = {0};

    dir.open(dir_name);
    dir.rewindDirectory(); // Back to the top
    int count = 0;
    while (file_test.openNext(&dir, O_RDONLY))
    {
        // If error there is no next file to open.
        if(file_test.getError() > 0) {
            file_test.close();
            break;
        }
        // no directories in CD image listing
        if (isCD && file_test.isDirectory())
        {
            file_test.close();
            continue;
        }
        toolboxGetName(file_test, name);
        // validate filename
        if(!toolboxFilenameValid(name, isCD))
        {
            file_test.close();
            continue;
        }
        // found file?
        if (count == index)
        {
            dir.close();
            return file_test;
        }
        else
        {
            file_test.close();
        }
        count++;
    }
    file_test.close();
    dir.close();
    return file_test;
}

// Devices that are active on this SCSI device.
static void onListDevices()
{
    for (int i = 0; i < NUM_SCSIID; i++)
    {
        const S2S_TargetCfg* cfg = s2s_getConfigById(i);
        if (cfg && s2s_isTargetEnabled(cfg))
        {
            scsiDev.data[i] = static_cast<int>(cfg->deviceType); // 2 == cd
        }
        else
        {
            scsiDev.data[i] = 0xFF; // not enabled target.
        }
    }
    scsiDev.dataLen = NUM_SCSIID;
    scsiDev.phase = DATA_IN;
}

// Returns API version and capability flags
static void onGetCapabilities()
{
    memset(scsiDev.data, 0, 8);
    scsiDev.data[0] = TOOLBOX_API_VERSION;
    scsiDev.data[1] = TOOLBOX_CAP_LARGE_TRANSFERS | TOOLBOX_CAP_LARGE_SEND | TOOLBOX_CAP_SET_WORKING_DIR;
    // bytes 2-7 reserved
    scsiDev.dataLen = 8;
    scsiDev.phase = DATA_IN;
}

// Set the working directory for file operations
static void onSetWorkingDir()
{
    uint8_t path_len = scsiDev.cdb[8];

    // Parameter list length of zero: no data to transfer, no state change.
    // Matches SCSI-2 convention used by MODE SELECT. Clients that want to
    // reset the override must send a 1-byte NUL path explicitly.
    if (path_len == 0)
    {
        dbgmsg("TOOLBOX SET_WORKING_DIR: zero-length, no change");
        scsiDev.phase = STATUS;
        return;
    }

    if (path_len > 64) path_len = 64;

    char path[65] = {0};
    scsiEnterPhase(DATA_OUT);
    scsiRead(reinterpret_cast<uint8_t*>(path), path_len, NULL);
    path[path_len] = '\0';

    if (path[0] == '\0')
    {
        // Empty C string reset to default
        g_toolbox_dir_override[0] = '\0';
        dbgmsg("TOOLBOX SET_WORKING_DIR: reset to default");
    }
    else
    {
        strncpy(g_toolbox_dir_override, path, MAX_FILE_PATH - 1);
        g_toolbox_dir_override[MAX_FILE_PATH - 1] = '\0';
        dbgmsg("TOOLBOX SET_WORKING_DIR: '", g_toolbox_dir_override, "'");
    }

    scsiDev.phase = STATUS;
}

// Get the current working directory for file operations
static void onGetWorkingDir()
{
    char dir_name[MAX_FILE_PATH] = {0};
    getEffectiveDir(dir_name);
    if (toolboxIsSJIS() && g_toolbox_dir_override[0] == '\0')
        utf8_to_sjis(dir_name, sizeof(dir_name), toolboxRealDir(dir_name));

    uint8_t alloc_len = scsiDev.cdb[8];
    if (alloc_len == 0) alloc_len = MAX_FILE_PATH;
    if (alloc_len > MAX_FILE_PATH) alloc_len = MAX_FILE_PATH;

    size_t path_len = strlen(dir_name) + 1; // include null terminator
    if (path_len > alloc_len) path_len = alloc_len;

    memset(scsiDev.data, 0, alloc_len);
    memcpy(scsiDev.data, dir_name, path_len);
    scsiDev.dataLen = alloc_len;
    scsiDev.phase = DATA_IN;

    dbgmsg("TOOLBOX GET_WORKING_DIR: '", dir_name, "'");
}

// Files the host may write to in place. They stay open over SCSI bus resets, since the host
// goes on writing to its disks after its operating system has reset the bus.
static FsFile g_write_files[TOOLBOX_WRITE_SLOTS];

void toolboxCloseWriteFiles()
{
    for (FsFile &file : g_write_files)
        file.close();
}

static void toolboxIllegalRequest()
{
    scsiDev.status = CHECK_CONDITION;
    scsiDev.target->sense.code = ILLEGAL_REQUEST;
    scsiDev.phase = STATUS;
}

// Only files below the shared directory can be written in place. The host can list any directory,
// and the images of the emulated drives are usually in the root directory.
static bool toolboxIsInSharedDir(const char *dir_name)
{
    char shared[MAX_FILE_PATH];
    getToolBoxSharedDir(shared);
    const char *base = shared;
    while (*base == '/') base++;
    while (*dir_name == '/') dir_name++;
    size_t len = strlen(base);
    while (len > 0 && base[len - 1] == '/') len--;
    return len > 0 && strncasecmp(dir_name, base, len) == 0 &&
           (dir_name[len] == '\0' || dir_name[len] == '/') && !strstr(dir_name, "..");
}

static void onWriteOpen(const char *dir_name)
{
    uint8_t slot = scsiDev.cdb[3];
    if (!ini_getbool("SCSI", "ToolboxFdWrite", false, CONFIGFILE))
    {
        toolboxIllegalRequest();
        return;
    }
    if (slot == 0xFF)
    {
        toolboxCloseWriteFiles();
        scsiDev.phase = STATUS;
        return;
    }
    if (slot >= TOOLBOX_WRITE_SLOTS || !toolboxIsInSharedDir(dir_name))
    {
        toolboxIllegalRequest();
        return;
    }
    FsFile &file = g_write_files[slot];
    file.close();
    FsFile found = get_file_from_index(scsiDev.cdb[2], dir_name);
    // The read-only attribute protects an image, like the tab of a floppy disk
    if (found.isOpen() && !found.isDirectory() && !found.isReadOnly())
    {
        uint32_t dir_index = found.dirIndex();
        found.close();
        FsFile dir;
        if (dir.open(dir_name))
            file.open(&dir, dir_index, O_RDWR);
    }
    if (!file.isOpen() || !file.isWritable())
    {
        file.close();
        toolboxIllegalRequest();
        return;
    }
    scsiDev.phase = STATUS;
}

static void onWriteBlocks()
{
    uint8_t slot = scsiDev.cdb[2];
    uint32_t block = ((uint32_t)scsiDev.cdb[3] << 16) | ((uint32_t)scsiDev.cdb[4] << 8) | scsiDev.cdb[5];
    uint32_t len = (uint32_t)scsiDev.cdb[6] * 512;
    uint64_t pos = (uint64_t)block * 512;

    // The size of the file never changes
    if (slot >= TOOLBOX_WRITE_SLOTS || !g_write_files[slot].isOpen() ||
        len == 0 || len > sizeof(scsiDev.data) || pos + len > g_write_files[slot].fileSize())
    {
        toolboxIllegalRequest();
        return;
    }

    int parityError = 0;
    scsiEnterPhase(DATA_OUT);
    scsiRead(scsiDev.data, len, &parityError);
    if (scsiDev.resetFlag)
        return;
    if (parityError)
    {
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ABORTED_COMMAND;
        scsiDev.target->sense.asc = SCSI_PARITY_ERROR;
        scsiDev.phase = STATUS;
        return;
    }

    // Answer only when the data is on the card, the user may switch off at any time.
    // Always seek from the start: after a failed write SdFat may already be in the next cluster
    // with the position unchanged, and a retry from there would go to the wrong place.
    // seekSet(0) alone does nothing when the position is already 0.
    FsFile &file = g_write_files[slot];
    if (!file.seekSet(1) || !file.seekSet(0) || !file.seekSet(pos) || file.write(scsiDev.data, len) != len || !file.sync())
    {
        logmsg("ERROR: Toolbox write failed, slot ", (int)slot, " block ", (int)block);
        file.clearWriteError();
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = MEDIUM_ERROR;
        scsiDev.target->sense.asc = WRITE_ERROR_AUTO_REALLOCATION_FAILED;
    }
    scsiDev.phase = STATUS;
}

// Handle 0xD9 metadata command with subcommands
// CDB[1] = subcommand
// CDB[8] = allocation length (0 = 8 for backward compatibility)
static void onMetadataCommand()
{
    uint8_t subcommand = scsiDev.cdb[1];

    // SET_WORKING_DIR uses CDB[8] as data length, not allocation length
    if (subcommand == TOOLBOX_SUBCMD_SET_WORKING_DIR)
    {
        dbgmsg("TOOLBOX_METADATA: SET_WORKING_DIR");
        onSetWorkingDir();
        return;
    }

    if (subcommand == TOOLBOX_SUBCMD_WRITE_OPEN)
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("TOOLBOX_METADATA: WRITE_OPEN");
        getEffectiveDir(img_dir);
        onWriteOpen(toolboxRealDir(img_dir));
        return;
    }

    if (subcommand == TOOLBOX_SUBCMD_WRITE_BLOCKS)
    {
        dbgmsg("TOOLBOX_METADATA: WRITE_BLOCKS");
        onWriteBlocks();
        return;
    }

    if (subcommand == TOOLBOX_SUBCMD_GET_WORKING_DIR)
    {
        dbgmsg("TOOLBOX_METADATA: GET_WORKING_DIR");
        onGetWorkingDir();
        return;
    }

    uint8_t alloc_len = scsiDev.cdb[8];

    // Treat 0 as 8 for backward compatibility with older clients
    if (alloc_len == 0)
    {
        alloc_len = 8;
    }

    // Currently max response is 8 bytes
    if (alloc_len > 8)
    {
        dbgmsg("TOOLBOX_METADATA: allocation length ", alloc_len, " exceeds maximum 8");
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        scsiDev.phase = STATUS;
        return;
    }

    switch (subcommand)
    {
        case TOOLBOX_SUBCMD_LIST_DEVICES:
            dbgmsg("TOOLBOX_METADATA: LIST_DEVICES");
            onListDevices();
            // Truncate to requested allocation length
            if (scsiDev.dataLen > alloc_len)
                scsiDev.dataLen = alloc_len;
            break;
        case TOOLBOX_SUBCMD_GET_CAPABILITIES:
            dbgmsg("TOOLBOX_METADATA: GET_CAPABILITIES");
            onGetCapabilities();
            // Truncate to requested allocation length
            if (scsiDev.dataLen > alloc_len)
                scsiDev.dataLen = alloc_len;
            break;
        default:
            dbgmsg("TOOLBOX_METADATA: Unknown subcommand ", subcommand);
            scsiDev.status = CHECK_CONDITION;
            scsiDev.target->sense.code = ILLEGAL_REQUEST;
            scsiDev.phase = STATUS;
            break;
    }
}

static void onSetNextCD(const char * img_dir)
{
    char name[MAX_FILE_PATH] = {0};
    char full_path[MAX_FILE_PATH * 2] = {0};
    uint8_t file_index = scsiDev.cdb[1];
    image_config_t &img = *(image_config_t*)scsiDev.target->cfg;
    FsFile next_cd = get_file_from_index(file_index, img_dir, true);
    size_t name_len = next_cd.getName(name, sizeof(name));
    next_cd.close();
    snprintf(full_path, (MAX_FILE_PATH * 2), "%s/%s", img_dir, name);
    if (name_len == 0 || strlen(full_path) >= MAX_FILE_PATH)
    {
        logmsg("ERROR: CD image name is too long: ", full_path);
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        scsiDev.phase = STATUS;
        return;
    }
    switchNextImage(img, full_path);
}

FsFile gFile; // global so we can keep it open while transferring.
void onGetFile10(const char * dir_name) {
    uint8_t index = scsiDev.cdb[1];

    uint32_t offset = ((uint32_t)scsiDev.cdb[2] << 24) | ((uint32_t)scsiDev.cdb[3] << 16) | ((uint32_t)scsiDev.cdb[4] << 8) | scsiDev.cdb[5];

    // CDB byte 6: number of 4K blocks to transfer (0 = 1 for backward compatibility)
    uint8_t block_count = scsiDev.cdb[6];
    if (block_count == 0) block_count = 1;

    if (offset == 0) // first time, open the file.
    {
        // Safety: ensure gFile is closed from any previous operation
        if (gFile.isOpen()) {
            gFile.close();
        }
        gFile = get_file_from_index(index, dir_name);
        if(!gFile.isDirectory() && !gFile.isReadable())
        {
            scsiDev.status = CHECK_CONDITION;
            scsiDev.target->sense.code = ILLEGAL_REQUEST;
            //SCSI_ASC_INVALID_FIELD_IN_CDB
            scsiDev.phase = STATUS;
            return;
        }
    }

    uint32_t file_total = gFile.size();
    uint32_t byte_offset = offset * 4096;
    uint32_t bytes_requested = (uint32_t)block_count * 4096;

    // Cap to remaining file size
    if (byte_offset + bytes_requested > file_total) {
        bytes_requested = (byte_offset < file_total) ? (file_total - byte_offset) : 0;
    }

    // Cap to buffer size
    if (bytes_requested > sizeof(scsiDev.data)) {
        bytes_requested = sizeof(scsiDev.data);
    }

    memset(scsiDev.data, 0, bytes_requested);
    gFile.seekSet(byte_offset);
    int bytes_read = gFile.read(scsiDev.data, bytes_requested);
    if(byte_offset + bytes_read >= file_total) // transfer done, close.
    {
        gFile.close();
    }
    scsiDev.dataLen = bytes_read;
    scsiDev.phase = DATA_IN;
}

/*
  Prepares a file for receiving. The file name is null terminated in the scsi data.
*/
static void onSendFilePrep(const char * dir_name)
{
    char file_name[32+1];

    scsiEnterPhase(DATA_OUT);
    scsiRead(static_cast<uint8_t *>(static_cast<void *>(file_name)), 32+1, NULL);
    file_name[32] = '\0';

    dbgmsg("TOOLBOX OPEN FILE FOR WRITE: '", file_name, "'");
    if (!SD.chdir(dir_name))
    {
        if (!SD.mkdir(dir_name) || !SD.chdir(dir_name))
        {
            logmsg("ERROR: Could not open or create BlueSCSI Toolbox shared dir: ", dir_name);
            scsiDev.status = CHECK_CONDITION;
            scsiDev.target->sense.code = ILLEGAL_REQUEST;
            scsiDev.phase = STATUS;
            return;
        }
    }
    // This truncates a file that may be open for in-place writes, its clusters can go to another file
    toolboxCloseWriteFiles();
    const char *real_name = file_name;
    if (toolboxIsSJIS())
    {
        sjis_to_utf8(g_toolbox_utf8, sizeof(g_toolbox_utf8), file_name);
        real_name = g_toolbox_utf8;
    }
    gFile.open(real_name, FILE_WRITE);
    SD.chdir("/");
    if(gFile.isOpen() && gFile.isWritable())
    {
        gFile.rewind();
        gFile.truncate();
        gFile.sync();
        // do i need to manually set phase to status here?
        return;
    } else {
        gFile.close();
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        //SCSI_ASC_INVALID_FIELD_IN_CDB
        scsiDev.phase = STATUS;
    }
}

static void onSendFileEnd(void)
{
    gFile.sync();
    gFile.close();
    scsiDev.phase = STATUS;
}

static void onSendFile10(void)
{
    if(!gFile.isOpen() || !gFile.isWritable())
    {
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        //SCSI_ASC_INVALID_FIELD_IN_CDB
        scsiDev.phase = STATUS;
        return;
    }

    // CDB[6] = block count for new block-based encoding (0 = use legacy CDB[1-2])
    uint8_t block_count = scsiDev.cdb[6];
    uint16_t bytes_sent;
    if (block_count > 0)
    {
        // New block-based encoding: transfer size = CDB[6] × 512 bytes
        bytes_sent = (uint16_t)block_count * 512;
    }
    else
    {
        // Legacy encoding: Number of bytes sent this request, 1..65535
        bytes_sent = ((uint16_t)scsiDev.cdb[1] << 8) | scsiDev.cdb[2];
    }
    // 512 byte offset of where to put these bytes.
    uint32_t offset     = ((uint32_t)scsiDev.cdb[3] << 16) | ((uint32_t)scsiDev.cdb[4] << 8) | scsiDev.cdb[5];

    // Do not allow buffer overrun
    if (bytes_sent > sizeof(scsiDev.data))
    {
        dbgmsg("TOOLBOX SEND FILE 10 ILLEGAL DATA SIZE");
        gFile.close();
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        scsiDev.phase = STATUS;
        return;
    }

    scsiEnterPhase(DATA_OUT);
    scsiRead(scsiDev.data, bytes_sent, NULL);
    gFile.seekCur(offset * 512);
    gFile.write(scsiDev.data, bytes_sent);
    if(gFile.getWriteError())
    {
        gFile.clearWriteError();
        gFile.close();
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        scsiDev.phase = STATUS;
        return;
    }
    //scsiDev.phase = STATUS;
}
static void onToggleDebug()
{
    if(scsiDev.cdb[1] == 0) // 0 == Set Debug, 1 == Get Debug State
    {
        g_log_debug = scsiDev.cdb[2];
        logmsg("Set debug logs to: ", g_log_debug);
        scsiDev.phase = STATUS;
    }
    else
    {
        logmsg("Debug currently set to: ", g_log_debug);
        scsiDev.data[0] = g_log_debug ? 0x1 : 0x0;
        scsiDev.dataLen = 1;
        scsiDev.phase = DATA_IN;
    }
}

static int getToolBoxSharedDir(char * dir_name)
{
  return ini_gets("SCSI", "ToolBoxSharedDir", "/shared", dir_name, MAX_FILE_PATH, CONFIGFILE);
}

extern "C" int scsiToolboxCommand()
{
    int commandHandled = 1;
    image_config_t &img = *(image_config_t*)scsiDev.target->cfg;
    uint8_t command = scsiDev.cdb[0];

    if (unlikely(command == BLUESCSI_TOOLBOX_COUNT_FILES))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("BLUESCSI_TOOLBOX_COUNT_FILES");
        getEffectiveDir(img_dir);
        doCountFiles(toolboxRealDir(img_dir, true));
    }
    else if (unlikely(command == BLUESCSI_TOOLBOX_LIST_FILES))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("BLUESCSI_TOOLBOX_LIST_FILES");
        getEffectiveDir(img_dir);
        onListFiles(toolboxRealDir(img_dir, true));
    }
    else if (unlikely(command == BLUESCSI_TOOLBOX_GET_FILE))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("BLUESCSI_TOOLBOX_GET_FILE");
        getEffectiveDir(img_dir);
        onGetFile10(toolboxRealDir(img_dir));
    }
    else if (unlikely(command == BLUESCSI_TOOLBOX_SEND_FILE_PREP))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("BLUESCSI_TOOLBOX_SEND_FILE_PREP");
        getEffectiveDir(img_dir);
        onSendFilePrep(toolboxRealDir(img_dir));
    }
    else if (unlikely(command == BLUESCSI_TOOLBOX_SEND_FILE_10))
    {
        dbgmsg("BLUESCSI_TOOLBOX_SEND_FILE_10");
        onSendFile10();
    }
    else if (unlikely(command == BLUESCSI_TOOLBOX_SEND_FILE_END))
    {
        dbgmsg("BLUESCSI_TOOLBOX_SEND_FILE_END");
        onSendFileEnd();
    }
    else if(unlikely(command == BLUESCSI_TOOLBOX_TOGGLE_DEBUG))
    {
        dbgmsg("BLUESCSI_TOOLBOX_TOGGLE_DEBUG");
        onToggleDebug();
    }
    else if(unlikely(command == BLUESCSI_TOOLBOX_LIST_CDS))
    {
        char img_dir[4]; // "CDF" + NUL
        dbgmsg("BLUESCSI_TOOLBOX_LIST_CDS");
        snprintf(img_dir, sizeof(img_dir), CD_IMG_DIR, scsiEncodeID(img.getTargetId()));
        onListFiles(img_dir, true);
    }
    else if(unlikely(command == BLUESCSI_TOOLBOX_SET_NEXT_CD))
    {
        char img_dir[4]; // "CDF" + NUL
        dbgmsg("BLUESCSI_TOOLBOX_SET_NEXT_CD");
        snprintf(img_dir, sizeof(img_dir), CD_IMG_DIR, scsiEncodeID(img.getTargetId()));
        onSetNextCD(img_dir);
    }
    else if(unlikely(command == BLUESCSI_TOOLBOX_METADATA))
    {
        dbgmsg("BLUESCSI_TOOLBOX_METADATA");
        onMetadataCommand();
    }
    else if (unlikely(command == BLUESCSI_TOOLBOX_COUNT_CDS))
    {
        char img_dir[4]; // "CDF" + NUL
        dbgmsg("BLUESCSI_TOOLBOX_COUNT_CDS");
        snprintf(img_dir, sizeof(img_dir), CD_IMG_DIR, scsiEncodeID(img.getTargetId()));
        doCountFiles(img_dir, true);
    }
    else
    {
        commandHandled = 0;
    }

    return commandHandled;
}
