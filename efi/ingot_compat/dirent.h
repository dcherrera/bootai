/* dirent.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_DIRENT_H
#define BA_INGOT_COMPAT_DIRENT_H
typedef struct ba_ingot_dir DIR;
struct dirent {
    char d_name[256];
};
DIR *opendir(const char *path);
struct dirent *readdir(DIR *d);
int closedir(DIR *d);
#endif
