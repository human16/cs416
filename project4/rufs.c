/*
 *  Copyright (C) 2023 CS416 Rutgers CS
 *	Tiny File System
 *	File:	rufs.c
 *
 */

#define FUSE_USE_VERSION 26

#include <fuse.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#include <sys/time.h>
#include <libgen.h>
#include <limits.h>

#include "block.h"
#include "rufs.h"

char diskfile_path[PATH_MAX];

// Declare your in-memory data structures here
struct superblock sb; 
bitmap_t inode_bitmap;
bitmap_t data_bitmap;

/* 
 * Get available inode number from bitmap
 */
int get_avail_ino() {

	// Step 1: Read inode bitmap from disk
	bio_read(sb.i_bitmap_blk, inode_bitmap);
	
	// Step 2: Traverse inode bitmap to find an available slot
	for (int i = 0; i < sb.max_inum; i++) {
		if (get_bitmap(inode_bitmap, i) == 0) {
			set_bitmap(inode_bitmap, i);
			bio_write(sb.i_bitmap_blk, inode_bitmap);
			return i;
		}
	}

	return -1;

	// Step 3: Update inode bitmap and write to disk 

	return 0;
}

/* 
 * Get available data block number from bitmap
 */
int get_avail_blkno() {

	// Step 1: Read data block bitmap from disk
	bio_read(sb.d_bitmap_blk, data_bitmap);

	// Step 2: Traverse data block bitmap to find an available slot
	for (int i = 0; i < sb.max_dnum; i++) {
		if (get_bitmap(data_bitmap, i) == 0) {
			set_bitmap(data_bitmap, i);
			bio_write(sb.d_bitmap_blk, data_bitmap);
			return sb.d_start_blk + i;
		}
	}

	return -1;
	// Step 3: Update data block bitmap and write to disk 

	return 0;
}

/* 
 * inode operations
 */
int readi(uint16_t ino, struct inode *inode) {

	// Step 1: Get the inode's on-disk block number
	int block_num = sb.i_start_blk + (ino / (BLOCK_SIZE / sizeof(struct inode)));

	// Step 2: Get offset of the inode in the inode on-disk block
	int offset = (ino % (BLOCK_SIZE / sizeof(struct inode))) * sizeof(struct inode);

	// Step 3: Read the block from disk and then copy into inode structure
	char buf[BLOCK_SIZE];
	bio_read(block_num, buf);
	memcpy(inode, buf + offset, sizeof(struct inode));

	return 0;
}

int writei(uint16_t ino, struct inode *inode) {

	// Step 1: Get the block number where this inode resides on disk
	int block_num = sb.i_start_blk + (ino / (BLOCK_SIZE / sizeof(struct inode)));

	// Step 2: Get the offset in the block where this inode resides on disk
	int offset = (ino % (BLOCK_SIZE / sizeof(struct inode))) * sizeof(struct inode);

	// Step 3: Write inode to disk 
	char buf[BLOCK_SIZE];
	bio_read(block_num, buf);
	memcpy(buf + offset, inode, sizeof(struct inode));
	bio_write(block_num, buf);

	return 0;
}


/* 
 * directory operations
 */
int dir_find(uint16_t ino, const char *fname, size_t name_len, struct dirent *dirent) {

	// Step 1: Call readi() to get the inode using ino (inode number of current directory)
	struct inode dir_inode;	
	readi(ino, &dir_inode);

	// Step 2: Get data block of current directory from inode
	int entries_per_blk = BLOCK_SIZE / sizeof(struct dirent);
	char buf[BLOCK_SIZE];
	struct dirent *entries = (struct dirent *)buf;

	// Step 3: Read directory's data blocks and check each directory entry.
	for (int i = 0; i < 16; i++) {
		if (dir_inode.direct_ptr[i] == 0) {
			continue;
		}

		bio_read(dir_inode.direct_ptr[i], buf);

		for (int j = 0; j < entries_per_blk; j++) {
			if (entries[j].valid && entries[j].len == name_len && strncmp(entries[j].name, fname, name_len) == 0) {
				memcpy(dirent, &entries[j], sizeof(struct dirent));
				return 0;
			}
		}
	}
	return -1;
}

int dir_add(struct inode dir_inode, uint16_t f_ino, const char *fname, size_t name_len) {

	// Step 1: Read dir_inode's data block and check each directory entry of dir_inode;
	int entries_per_blk = BLOCK_SIZE / sizeof(struct dirent);
	char buf[BLOCK_SIZE];
	struct dirent *entries = (struct dirent *)buf;

	if (name_len >= sizeof(entries[0].name)) {
		return -ENAMETOOLONG;
	}

	int free_blk_idx = -1;
	int free_entry_idx = -1;

	// Step 2: Check if fname (directory name) is already used in other entries
	for (int i = 0; i < 16; i++) { // 16 = number of direct_ptr entries in rufs.h
		if (dir_inode.direct_ptr[i] == 0) {
			continue;
		}

		bio_read(dir_inode.direct_ptr[i], entries);

		for (int j = 0; j < entries_per_blk; j++) {
			if (entries[j].valid) {
				if (strcmp(entries[j].name, fname) == 0) {
					return -EEXIST; 
				}
			} else if (free_blk_idx == -1) {
				free_blk_idx = i;
				free_entry_idx = j;
			}
		}
	}

	// Step 3: Add directory entry in dir_inode's data block and write to disk
	if (free_blk_idx != -1) {
		bio_read(dir_inode.direct_ptr[free_blk_idx], entries);
		entries[free_entry_idx].ino = f_ino;
		entries[free_entry_idx].valid = 1;
		entries[free_entry_idx].len = name_len;
		strncpy(entries[free_entry_idx].name, fname, name_len);
		entries[free_entry_idx].name[name_len] = '\0';

		bio_write(dir_inode.direct_ptr[free_blk_idx], entries);
	} else {
		int new_ptr_idx = -1;
		for (int i = 0; i < 16; i++) {
			if (dir_inode.direct_ptr[i] == 0) {
				new_ptr_idx = i;
				break;
			}
		}
		if (new_ptr_idx == -1) {
			return -ENOSPC; 
		}

		int new_blk = get_avail_blkno();
		if (new_blk < 0) {
			return -ENOSPC;
		}

		memset(entries, 0, BLOCK_SIZE);
		entries[0].ino = f_ino;
		entries[0].valid = 1;
		entries[0].len = name_len;
		strncpy(entries[0].name, fname, name_len);
		entries[0].name[name_len] = '\0';

		bio_write(new_blk, entries);
		dir_inode.direct_ptr[new_ptr_idx] = new_blk;
	}
	

	// Allocate a new data block for this directory if it does not exist

	// Update directory inode
	dir_inode.size += sizeof(struct dirent);
	time(&dir_inode.vstat.st_mtime);

	// Write directory entry
	writei(dir_inode.ino, &dir_inode);


	return 0;
}

int dir_remove(struct inode dir_inode, const char *fname, size_t name_len) {

	// Step 1: Read dir_inode's data block and checks each directory entry of dir_inode
	int entries_per_blk = BLOCK_SIZE / sizeof(struct dirent);
	char buf[BLOCK_SIZE];
	struct dirent *entries = (struct dirent *)buf;
	// Step 2: Check if fname exist
	for (int i = 0; i < 16; i++) {
		if (dir_inode.direct_ptr[i] == 0) {
			continue;
		}

		bio_read(dir_inode.direct_ptr[i], entries);

		for (int j = 0; j < entries_per_blk; j++) {
			if (entries[j].valid && entries[j].len == name_len && strncmp(entries[j].name, fname, name_len) == 0) {
				entries[j].valid = 0;
				bio_write(dir_inode.direct_ptr[i], entries);
				dir_inode.size -= sizeof(struct dirent);
				time(&dir_inode.vstat.st_mtime);
				writei(dir_inode.ino, &dir_inode);
				return 0;
			}
		}
	}

	// Step 3: If exist, then remove it from dir_inode's data block and write to disk

	return -ENOENT;
}

/* 
 * namei operation
 */
int get_node_by_path(const char *path, uint16_t ino, struct inode *inode) {
	
	// Step 1: Resolve the path name, walk through path, and finally, find its inode.
	// Note: You could either implement it in a iterative way or recursive way
	if (strcmp(path, "/") == 0) {
		readi(ino, inode);
		if (!inode->valid) {
			return -ENOENT;
		}
		return 0;
	}

	char *mod_path = strdup(path);
	char *token = strtok(mod_path, "/");
	while (token != NULL) {
		readi(ino, inode);
		if (!inode->valid) {
			free(mod_path);
			return -ENOENT;
		}
		if (inode->type != S_IFDIR) {
			free(mod_path);
			return -ENOTDIR;
		}

		struct dirent dir_entry;
		if (dir_find(ino, token, strlen(token), &dir_entry) < 0) {
			free(mod_path);
			return -ENOENT;
		}

		readi(dir_entry.ino, inode);
		ino = dir_entry.ino;
		token = strtok(NULL, "/");
	}

	free(mod_path);

	readi(ino, inode);
	if (!inode->valid) {
		return -ENOENT;
	}

	return 0;
}

/* 
 * Make file system
 */
int rufs_mkfs() {

	// Call dev_init() to initialize (Create) Diskfile
	dev_init(diskfile_path);

	// write superblock information
	sb.magic_num = MAGIC_NUM;
	sb.max_inum = MAX_INUM;
	sb.max_dnum = MAX_DNUM;
	
	int inodes_per_block = BLOCK_SIZE / sizeof(struct inode);
	int inode_blocks = (MAX_INUM + inodes_per_block - 1) / inodes_per_block;

	sb.i_bitmap_blk = 1;
	sb.d_bitmap_blk = 2;
	sb.i_start_blk  = 3;
	sb.d_start_blk  = 3 + inode_blocks;

	char buf[BLOCK_SIZE];
	memset(buf, 0, BLOCK_SIZE);
	memcpy(buf, &sb, sizeof(struct superblock)); 
	bio_write(0, buf);

	// initialize inode bitmap
	inode_bitmap = (bitmap_t)malloc(BLOCK_SIZE);
	memset(inode_bitmap, 0, BLOCK_SIZE);

	// initialize data block bitmap
	data_bitmap = (bitmap_t)malloc(BLOCK_SIZE);
	memset(data_bitmap, 0, BLOCK_SIZE);

	// update bitmap information for root directory
	set_bitmap(inode_bitmap, 0);
	set_bitmap(data_bitmap, 0);

	// write to diskfile
	bio_write(sb.i_bitmap_blk, inode_bitmap);
	bio_write(sb.d_bitmap_blk, data_bitmap);

	// update inode for root directory
	struct inode root_inode;
	memset(&root_inode, 0, sizeof(struct inode));

	root_inode.ino = 0;
	root_inode.valid = 1;
	root_inode.size = 0;
	root_inode.type = S_IFDIR;
	root_inode.link = 2;
	root_inode.direct_ptr[0] = sb.d_start_blk;

	root_inode.vstat.st_mode = S_IFDIR | 0755;
	root_inode.vstat.st_nlink = 2;
	root_inode.vstat.st_uid = getuid();
	root_inode.vstat.st_gid = getgid();
	time(&root_inode.vstat.st_mtime);

	char zero_blk[BLOCK_SIZE];
	memset(zero_blk, 0, BLOCK_SIZE);
	bio_write(sb.d_start_blk, zero_blk);

	writei(0, &root_inode);

	return 0;
}


/* 
 * FUSE file operations
 */
static void *rufs_init(struct fuse_conn_info *conn) {

	// Step 1a: If disk file is not found, call mkfs
	if (dev_open(diskfile_path) == -1) {
		rufs_mkfs();
	} else {
		char buf[BLOCK_SIZE];
		bio_read(0, buf);
		memcpy(&sb, buf, sizeof(struct superblock));

		inode_bitmap = (bitmap_t)malloc(BLOCK_SIZE);
		data_bitmap = (bitmap_t)malloc(BLOCK_SIZE);
		bio_read(sb.i_bitmap_blk, inode_bitmap);
		bio_read(sb.d_bitmap_blk, data_bitmap);
	}

  // Step 1b: If disk file is found, just initialize in-memory data structures
  // and read superblock from disk

	return NULL;
}

static void rufs_destroy(void *userdata) {

	// Step 1: De-allocate in-memory data structures
	free(inode_bitmap);
	free(data_bitmap);

	// Step 2: Close diskfile
	dev_close();
}

static int rufs_getattr(const char *path, struct stat *stbuf) {

	// Step 1: call get_node_by_path() to get inode from path
	struct inode inode;
	if (get_node_by_path(path, 0, &inode) < 0) {
		return -ENOENT;
	}
	// Step 2: fill attribute of file into stbuf from inode
	memset(stbuf, 0, sizeof(struct stat));
	stbuf->st_ino    = inode.ino;
	stbuf->st_uid    = getuid();
	stbuf->st_gid    = getgid();
	stbuf->st_size   = inode.size;
	stbuf->st_nlink  = inode.link;
	stbuf->st_mode   = inode.vstat.st_mode;
	stbuf->st_mtime  = inode.vstat.st_mtime;

	return 0;
}

static int rufs_opendir(const char *path, struct fuse_file_info *fi) {

	// Step 1: Call get_node_by_path() to get inode from path

	struct inode inode;
	if (get_node_by_path(path, 0, &inode) < 0) {
		return -1;
	}

	if (inode.type != S_IFDIR) {
		return -ENOTDIR;
	}


	fi->fh = inode.ino;

	// Step 2: If not find, return -1

    return 0;
}

static int rufs_readdir(const char *path, void *buffer, fuse_fill_dir_t filler, off_t offset, struct fuse_file_info *fi) {

	// Step 1: Call get_node_by_path() to get inode from path
	struct inode inode;
	if (get_node_by_path(path, 0, &inode) < 0) {
		return -1;
	}

	// Step 2: Read directory entries from its data blocks, and copy them to filler
	readi(inode.ino, &inode);
	int entries_per_blk = BLOCK_SIZE / sizeof(struct dirent);
	char buf[BLOCK_SIZE];
	struct dirent *entries = (struct dirent *)buf;
	for (int i = 0; i < 16; i++) {
		if (inode.direct_ptr[i] == 0) {
			continue;
		}
		bio_read(inode.direct_ptr[i], entries);
		for (int j = 0; j < entries_per_blk; j++) {
			if (entries[j].valid) {
				filler(buffer, entries[j].name, NULL, 0);
			}
		}
	}

	return 0;
}


static int rufs_mkdir(const char *path, mode_t mode) {

	// Step 1: Use dirname() and basename() to separate parent directory path and target directory name
	char parent_buf[PATH_MAX];
	char base_buf[PATH_MAX];
	strncpy(parent_buf, path, PATH_MAX - 1);
	parent_buf[PATH_MAX - 1] = '\0';
	strncpy(base_buf, path, PATH_MAX - 1);
	base_buf[PATH_MAX - 1] = '\0';

	char *parent_path = dirname(parent_buf);
	char *base_name   = basename(base_buf);

	// Step 2: Call get_node_by_path() to get inode of parent directory
	struct inode parent_inode;
	if (get_node_by_path(parent_path, 0, &parent_inode) < 0) {
		return -ENOENT;
	}

	struct dirent dir_entry;
	if (dir_find(parent_inode.ino, base_name, strlen(base_name), &dir_entry) == 0) {
		return -EEXIST;
	}

	// Step 3: Call get_avail_ino() to get an available inode number
	int ino = get_avail_ino();
	if (ino < 0) {
		return -ENOSPC;
	}

	// Step 4: Update inode for target directory
	int new_blk = get_avail_blkno();
	if (new_blk < 0) {
		bio_read(sb.i_bitmap_blk, inode_bitmap);
		unset_bitmap(inode_bitmap, ino);
		bio_write(sb.i_bitmap_blk, inode_bitmap);
		return -ENOSPC;
	}

	struct inode new_inode;
	memset(&new_inode, 0, sizeof(struct inode));
	new_inode.ino   = (uint16_t)ino;
	new_inode.valid = 1;
	new_inode.size  = 0;
	new_inode.type  = S_IFDIR;
	new_inode.link  = 2;
	new_inode.direct_ptr[0] = new_blk;

	char zero_blk[BLOCK_SIZE];
	memset(zero_blk, 0, BLOCK_SIZE);
	bio_write(new_blk, zero_blk);

	// Step 5: Call dir_add() to add directory entry of target directory to parent directory
	int ret = dir_add(parent_inode, (uint16_t)ino, base_name, strlen(base_name));
	if (ret < 0) {
		bio_read(sb.i_bitmap_blk, inode_bitmap);
		unset_bitmap(inode_bitmap, ino);
		bio_write(sb.i_bitmap_blk, inode_bitmap);
		bio_read(sb.d_bitmap_blk, data_bitmap);
		unset_bitmap(data_bitmap, new_blk - sb.d_start_blk);
		bio_write(sb.d_bitmap_blk, data_bitmap);
		return ret;
	}

	time(&new_inode.vstat.st_mtime);
	new_inode.vstat.st_mode  = S_IFDIR | mode;
	new_inode.vstat.st_nlink = 2;
	new_inode.vstat.st_uid   = getuid();
	new_inode.vstat.st_gid   = getgid();

	// Step 6: Call writei() to write inode to disk
	writei(ino, &new_inode);

	return 0;
}

static int rufs_rmdir(const char *path) {

	// Step 1: Use dirname() and basename() to separate parent directory path and target directory name
	char parent_buf[PATH_MAX];
	char base_buf[PATH_MAX];
	strncpy(parent_buf, path, PATH_MAX - 1);
	parent_buf[PATH_MAX - 1] = '\0';
	strncpy(base_buf, path, PATH_MAX - 1);
	base_buf[PATH_MAX - 1] = '\0';

	char *parent_path = dirname(parent_buf);
	char *base_name   = basename(base_buf);

	// Step 2: Call get_node_by_path() to get inode of target directory
	struct inode target_inode;
	if (get_node_by_path(path, 0, &target_inode) < 0) {
		return -ENOENT;
	}

	// Step 3: Clear data block bitmap of target directory
	int entries_per_blk = BLOCK_SIZE / sizeof(struct dirent);
	char buf[BLOCK_SIZE];
	struct dirent *entries = (struct dirent *)buf;

	for (int i = 0; i < 16; i++) {
		if (target_inode.direct_ptr[i] == 0) {
			continue;
		}

		bio_read(target_inode.direct_ptr[i], buf);

		for (int j = 0; j < entries_per_blk; j++) {
			if (entries[j].valid) {
				return -ENOTEMPTY;
			}
		}
	}

	bio_read(sb.d_bitmap_blk, data_bitmap);

	for (int i = 0; i < 16; i++) {
		if (target_inode.direct_ptr[i] != 0) {
			unset_bitmap(data_bitmap, target_inode.direct_ptr[i] - sb.d_start_blk);
			target_inode.direct_ptr[i] = 0;
		}
	}
	bio_write(sb.d_bitmap_blk, data_bitmap);

	// Step 4: Clear inode bitmap and invalidate inode
	bio_read(sb.i_bitmap_blk, inode_bitmap);
	unset_bitmap(inode_bitmap, target_inode.ino);
	bio_write(sb.i_bitmap_blk, inode_bitmap);

	target_inode.valid = 0;
	target_inode.size = 0;
	target_inode.link = 0;
	writei(target_inode.ino, &target_inode);

	// Step 5: Call get_node_by_path() to get inode of parent directory
	struct inode parent_inode;
	if (get_node_by_path(parent_path, 0, &parent_inode) < 0) {
		return -ENOENT;
	}

	// Step 6: Call dir_remove() to remove directory entry of target directory in its parent directory
	dir_remove(parent_inode, base_name, strlen(base_name));

	return 0;
}

static int rufs_releasedir(const char *path, struct fuse_file_info *fi) {
	// For this project, you don't need to fill this function
	// But DO NOT DELETE IT!
    return 0;
}

static int rufs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {

	// Step 1: Use dirname() and basename() to separate parent directory path and target file name
	char parent_buf[PATH_MAX];
	char base_buf[PATH_MAX];
	strncpy(parent_buf, path, PATH_MAX - 1);
	parent_buf[PATH_MAX - 1] = '\0';
	strncpy(base_buf, path, PATH_MAX - 1);
	base_buf[PATH_MAX - 1] = '\0';

	char *parent_path = dirname(parent_buf);
	char *base_name   = basename(base_buf);

	// Step 2: Call get_node_by_path() to get inode of parent directory
	struct inode parent_inode;
	if (get_node_by_path(parent_path, 0, &parent_inode) < 0) {
		return -ENOENT;
	}

	struct dirent dir_entry;
	if (dir_find(parent_inode.ino, base_name, strlen(base_name), &dir_entry) == 0) {
		return -EEXIST;
	}

	// Step 3: Call get_avail_ino() to get an available inode number
	int ino = get_avail_ino();
	if (ino < 0) {
		return -ENOSPC;
	}

	// Step 4: Call dir_add() to add directory entry of target file to parent directory
	int ret = dir_add(parent_inode, (uint16_t)ino, base_name, strlen(base_name));
	if (ret < 0) {
		bio_read(sb.i_bitmap_blk, inode_bitmap);
		unset_bitmap(inode_bitmap, ino);
		bio_write(sb.i_bitmap_blk, inode_bitmap);
		return ret;
	}

	// Step 5: Update inode for target file
	struct inode new_inode;
	memset(&new_inode, 0, sizeof(struct inode));
	new_inode.ino   = (uint16_t)ino;
	new_inode.valid = 1;
	new_inode.size  = 0;
	new_inode.type  = S_IFREG;
	new_inode.link  = 1;

	time(&new_inode.vstat.st_mtime);
	new_inode.vstat.st_mode  = S_IFREG | mode;
	new_inode.vstat.st_nlink = 1;
	new_inode.vstat.st_uid   = getuid();
	new_inode.vstat.st_gid   = getgid();

	// Step 6: Call writei() to write inode to disk
	writei(ino, &new_inode);

	return 0;
}
static int rufs_open(const char *path, struct fuse_file_info *fi) {

	// Step 1: Call get_node_by_path() to get inode from path
	struct inode inode;
	if (get_node_by_path(path, 0, &inode) < 0) {
		return -1;
	}

	fi->fh = inode.ino;

	// Step 2: If not find, return -1

	return 0;
}

static int rufs_read(const char *path, char *buffer, size_t size, off_t offset, struct fuse_file_info *fi) {

	// Step 1: You could call get_node_by_path() to get inode from path
	struct inode target_inode;
	if (get_node_by_path(path, 0, &target_inode) < 0) {
		return -ENOENT;
	}
	if (offset >= target_inode.size) {
		return 0;
	}
	if (offset + size > target_inode.size) {
		size = target_inode.size - offset;
	}

	// Step 2: Based on size and offset, read its data blocks from disk
	// Step 3: Copy the correct amount of data from offset to buffer
	char buf[BLOCK_SIZE];
	size_t bytes_read = 0;

	while (bytes_read < size) {
		size_t cur_offset = offset + bytes_read;
		int blk_idx = cur_offset / BLOCK_SIZE;
		int blk_offset = cur_offset % BLOCK_SIZE;

		if (blk_idx >= 16) {
			break;
		}

		size_t bytes_to_read = BLOCK_SIZE - blk_offset;
		if (bytes_to_read > size - bytes_read) {
			bytes_to_read = size - bytes_read;
		}

		if (target_inode.direct_ptr[blk_idx] == 0) {
			memset(buffer + bytes_read, 0, bytes_to_read);
		} else {
			bio_read(target_inode.direct_ptr[blk_idx], buf);
			memcpy(buffer + bytes_read, buf + blk_offset, bytes_to_read);
		}

		bytes_read += bytes_to_read;
	}

	// Note: this function should return the amount of bytes you read from disk
	return bytes_read;
}

static int rufs_write(const char *path, const char *buffer, size_t size, off_t offset, struct fuse_file_info *fi) {
	
	// Step 1: You could call get_node_by_path() to get inode from path
	struct inode target_inode;
	if (get_node_by_path(path, 0, &target_inode) < 0) {
		return -ENOENT;
	}

	// Step 2: Based on size and offset, read its data blocks from disk
	char buf[BLOCK_SIZE];
	size_t bytes_written = 0;

	while (bytes_written < size) {
		size_t cur_offset = offset + bytes_written;
		int blk_idx = cur_offset / BLOCK_SIZE;
		int blk_offset = cur_offset % BLOCK_SIZE;

		if (blk_idx >= 16) {
			if (bytes_written == 0) {
				return -EFBIG;
			}
			break;
		}

		size_t bytes_to_write = BLOCK_SIZE - blk_offset;
		if (bytes_to_write > size - bytes_written) {
			bytes_to_write = size - bytes_written;
		}

		if (target_inode.direct_ptr[blk_idx] == 0) {
			int new_blk = get_avail_blkno();
			if (new_blk < 0) {
				if (bytes_written == 0) {
					return -ENOSPC;
				}
				break;
			}
			target_inode.direct_ptr[blk_idx] = new_blk;
			memset(buf, 0, BLOCK_SIZE);
		} else {
			bio_read(target_inode.direct_ptr[blk_idx], buf);
		}

		memcpy(buf + blk_offset, buffer + bytes_written, bytes_to_write);
		bio_write(target_inode.direct_ptr[blk_idx], buf);

		bytes_written += bytes_to_write;
	}

	// Step 3: Write the correct amount of data from offset to disk

	// Step 4: Update the inode info and write it to disk
	if (offset + bytes_written > target_inode.size) {
		target_inode.size = offset + bytes_written;
	}
	time(&target_inode.vstat.st_mtime);
	writei(target_inode.ino, &target_inode);

	// Note: this function should return the amount of bytes you write to disk
	return bytes_written;
}

static int rufs_unlink(const char *path) {

	// Step 1: Use dirname() and basename() to separate parent directory path and target file name
	char parent_buf[PATH_MAX];
	char base_buf[PATH_MAX];
	strncpy(parent_buf, path, PATH_MAX - 1);
	parent_buf[PATH_MAX - 1] = '\0';
	strncpy(base_buf, path, PATH_MAX - 1);
	base_buf[PATH_MAX - 1] = '\0';

	char *parent_path = dirname(parent_buf);
	char *base_name   = basename(base_buf);

	// Step 2: Call get_node_by_path() to get inode of target file
	struct inode target_inode;
	if (get_node_by_path(path, 0, &target_inode) < 0) {
		return -ENOENT;
	}

	// Step 3: Clear data block bitmap of target file
	bio_read(sb.d_bitmap_blk, data_bitmap);
	for (int i = 0; i < 16; i++) {
		if (target_inode.direct_ptr[i] != 0) {
			unset_bitmap(data_bitmap, target_inode.direct_ptr[i] - sb.d_start_blk);
			target_inode.direct_ptr[i] = 0;
		}
	}
	bio_write(sb.d_bitmap_blk, data_bitmap);

	// Step 4: Clear inode bitmap and invalidate inode
	bio_read(sb.i_bitmap_blk, inode_bitmap);
	unset_bitmap(inode_bitmap, target_inode.ino);
	bio_write(sb.i_bitmap_blk, inode_bitmap);

	target_inode.valid = 0;
	target_inode.size = 0;
	target_inode.link = 0;
	writei(target_inode.ino, &target_inode);

	// Step 5: Call get_node_by_path() to get inode of parent directory
	struct inode parent_inode;
	if (get_node_by_path(parent_path, 0, &parent_inode) < 0) {
		return -ENOENT;
	}

	// Step 6: Call dir_remove() to remove directory entry of target file in its parent directory
	dir_remove(parent_inode, base_name, strlen(base_name));

	return 0;
}

static int rufs_truncate(const char *path, off_t size) {
	// For this project, you don't need to fill this function
	// But DO NOT DELETE IT!
    return 0;
}

static int rufs_release(const char *path, struct fuse_file_info *fi) {
	// For this project, you don't need to fill this function
	// But DO NOT DELETE IT!
	return 0;
}

static int rufs_flush(const char * path, struct fuse_file_info * fi) {
	// For this project, you don't need to fill this function
	// But DO NOT DELETE IT!
    return 0;
}

static int rufs_utimens(const char *path, const struct timespec tv[2]) {
	// For this project, you don't need to fill this function
	// But DO NOT DELETE IT!
    return 0;
}


static struct fuse_operations rufs_ope = {
	.init		= rufs_init,
	.destroy	= rufs_destroy,

	.getattr	= rufs_getattr,
	.readdir	= rufs_readdir,
	.opendir	= rufs_opendir,
	.releasedir	= rufs_releasedir,
	.mkdir		= rufs_mkdir,
	.rmdir		= rufs_rmdir,

	.create		= rufs_create,
	.open		= rufs_open,
	.read 		= rufs_read,
	.write		= rufs_write,
	.unlink		= rufs_unlink,

	.truncate   = rufs_truncate,
	.flush      = rufs_flush,
	.utimens    = rufs_utimens,
	.release	= rufs_release
};


int main(int argc, char *argv[]) {
	int fuse_stat;

	getcwd(diskfile_path, PATH_MAX);
	strcat(diskfile_path, "/DISKFILE");

	fuse_stat = fuse_main(argc, argv, &rufs_ope, NULL);

	return fuse_stat;
}

