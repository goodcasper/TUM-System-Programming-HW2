#define FUSE_USE_VERSION 29

#include <fuse.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

// 這個檔案系統使用的資料結構 每個節點代表目錄或檔案
typedef struct node {
    char *name;
    // metadata
    mode_t mode; // 檔案類型 權限
    uid_t uid; // user id (誰擁有這個檔案)
    gid_t gid; // group id 
    time_t atime, mtime, ctime; // access, modify, change
    off_t size; // file size

    char *data;      // regular file content
    char *linkto;    // symlink target

    // 結構關係
    struct node *parent;
    struct node *children;
    struct node *next;
} node;

static node *root = NULL; // 檔案系統的根節點
static char backing_path[4096] = {0}; // 存在硬碟的路徑位置

// 決定filesystem 持久化檔案（image file)路徑
static const char *image_path(void) {
    const char *p = getenv("MEMFS_BACKING_FILE");
    if (p && *p) return p;
    return backing_path[0] ? backing_path : NULL;
}

// 建立一個節點並初始化內容
static node *new_node(const char *name, mode_t mode) {
    node *n = calloc(1, sizeof(node)); // 配置一個大小為node的記憶體空間 且初始化為0
    if (!n) return NULL;
    n->name = strdup(name ? name : "");
    if (!n->name) { free(n); return NULL; }

    n->mode = mode;
    n->uid = getuid();
    n->gid = getgid();
    n->atime = n->mtime = n->ctime = time(NULL);
    return n;
}

// 確保root存在
static int ensure_root(void) {
    if (root) return 0;
    root = new_node("", S_IFDIR | 0755);
    return root ? 0 : -ENOMEM;
}

// 加入child子節點 (頭插法)
static void add_child(node *dir, node *child) {
    child->parent = dir;
    child->next = dir->children;
    dir->children = child;
}

// 尋找節點
static node *find_child(node *dir, const char *name) {
    for (node *c = dir->children; c; c = c->next)
        if (strcmp(c->name, name) == 0) return c;
    return NULL;
}

// 輸入路徑 回傳對應的節點
static node *resolve_path(const char *path) {
    if (!path || path[0] != '/') return NULL; // path是空 or 不是絕對路徑就回傳
    if (strcmp(path, "/") == 0) return root; // 看是否是根節點

    char *tmp = strdup(path); // 配置記憶體並複製內容
    if (!tmp) return NULL;

    node *cur = root;
    char *save = NULL; // 保存解析進度的指標

    for (char *tok = strtok_r(tmp + 1, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (!cur || !S_ISDIR(cur->mode)) { cur = NULL; break; } // cur是空的(不存在) or 不是資料夾 就會break
        cur = find_child(cur, tok); // 在某個目錄裡找名字符合的子節點
    }
    free(tmp);
    return cur;
}

// 切割路徑 分成父目錄和檔名
static int split_parent_base(const char *path, char **parent_out, char **base_out) {
    if (!path || path[0] != '/') return -EINVAL;

    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;

    char *dup = strndup(path, len);
    if (!dup) return -ENOMEM;
    if (strcmp(dup, "/") == 0) { free(dup); return -EINVAL; }

    char *slash = strrchr(dup, '/');
    if (!slash) { free(dup); return -EINVAL; }

    char *base = slash + 1;
    *slash = '\0';

    if (strlen(base) > 255) { free(dup); return -ENAMETOOLONG; }

    *parent_out = strdup(*dup ? dup : "/");
    *base_out = strdup(base);
    free(dup);

    if (!*parent_out || !*base_out) {
        free(*parent_out);
        free(*base_out);
        return -ENOMEM;
    }
    return 0;
}

// 建立child node 1.解析path 2.檢查合法性 3.建立node 4.掛到tree上
static int create_child(const char *path, mode_t mode, node **out) {
    char *parent = NULL, *base = NULL;
    int r = split_parent_base(path, &parent, &base);
    if (r) return r;

    node *p = resolve_path(parent);
    if (!p) { free(parent); free(base); return -ENOENT; }
    if (!S_ISDIR(p->mode)) { free(parent); free(base); return -ENOTDIR; } // 不是目錄
    if (find_child(p, base)) { free(parent); free(base); return -EEXIST; } // 不允許重複

    node *n = new_node(base, mode);
    if (!n) { free(parent); free(base); return -ENOMEM; }

    add_child(p, n);
    if (out) *out = n;

    free(parent);
    free(base);
    return 0;
}

// 把整個file system從某個節點開始free掉
static void free_tree(node *n) {
    if (!n) return;
    for (node *c = n->children; c;) {
        node *next = c->next;
        free_tree(c);
        c = next;
    }
    free(n->name);
    free(n->data);
    free(n->linkto);
    free(n);
}

// 計算整體檔案大小
static size_t sum_file_bytes(node *n) {
    if (!n) return 0;
    size_t sum = S_ISREG(n->mode) ? (size_t)n->size : 0;
    for (node *c = n->children; c; c = c->next) sum += sum_file_bytes(c);
    return sum;
}

// 計算檔案數量
static size_t count_regular_files(node *n) {
    if (!n) return 0;
    size_t cnt = S_ISREG(n->mode) ? 1 : 0;
    for (node *c = n->children; c; c = c->next) cnt += count_regular_files(c);
    return cnt;
}

// 輸入node 輸出路徑 主要使用在保存檔案時會使用到路徑
static char *build_fullpath(node *n) {
    if (!n) return NULL;
    if (!n->parent) return strdup("/");

    size_t depth = 0, total = 1;
    for (node *p = n; p && p->parent; p = p->parent) {
        depth++;
        total += strlen(p->name) + 1;
    }

    node **stk = malloc(depth * sizeof(*stk));
    if (!stk) return NULL;

    size_t i = 0;
    for (node *p = n; p && p->parent; p = p->parent) stk[i++] = p;

    char *buf = malloc(total + 1);
    if (!buf) { free(stk); return NULL; }

    size_t pos = 0;
    buf[pos++] = '/';
    for (ssize_t k = (ssize_t)depth - 1; k >= 0; --k) {
        size_t l = strlen(stk[k]->name);
        memcpy(buf + pos, stk[k]->name, l);
        pos += l;
        if (k) buf[pos++] = '/';
    }
    buf[pos] = '\0';

    free(stk);
    return buf;
}

// binary資料轉為hex 目的是寫入文字檔(debug方便)
static void hex_encode(const unsigned char *in, size_t n, char **out) {
    static const char *hex = "0123456789abcdef";
    *out = malloc(n * 2 + 1);
    if (!*out) return;
    for (size_t i = 0; i < n; ++i) {
        (*out)[2 * i]     = hex[(in[i] >> 4) & 0xF];
        (*out)[2 * i + 1] = hex[in[i] & 0xF];
    }
    (*out)[n * 2] = '\0';
}

// 將單一 hex 字元轉為數值（0 ~ 15）
static int hex_val(char c) {
    if ('0' <= c && c <= '9') return c - '0';
    if ('a' <= c && c <= 'f') return c - 'a' + 10;
    if ('A' <= c && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 將 hex 字串還原為 binary 資料
static int hex_decode(const char *in, unsigned char **out, size_t *out_n) {
    size_t len = strlen(in);
    if (len % 2) return -1;

    *out = malloc(len / 2);
    if (!*out) return -1;

    for (size_t i = 0; i < len; i += 2) {
        int hi = hex_val(in[i]);
        int lo = hex_val(in[i + 1]);
        if (hi < 0 || lo < 0) {
            free(*out);
            return -1;
        }
        (*out)[i / 2] = (unsigned char)((hi << 4) | lo);
    }
    *out_n = len / 2;
    return 0;
}

// 把一個node(含子樹)寫成文字格式存到檔案
static int save_node(FILE *fp, node *n) {
    if (!n) return 0;

    char *path = build_fullpath(n);
    if (!path) return -ENOMEM;

    if (S_ISDIR(n->mode)) { // 目錄
        fprintf(fp, "DIR %s\n", path);
    } else if (S_ISLNK(n->mode)) { // 存著路徑的檔案
        fprintf(fp, "LNK %s -> %s\n", path, n->linkto ? n->linkto : "");
    } else if (S_ISREG(n->mode)) { // 檔案
        fprintf(fp, "FILE %s %lld\n", path, (long long)n->size);
        if (n->size > 0 && n->data) {
            char *hex = NULL;
            hex_encode((unsigned char *)n->data, (size_t)n->size, &hex);
            if (!hex) { free(path); return -ENOMEM; }
            fprintf(fp, "%s\n", hex);
            free(hex);
        } else {
            fprintf(fp, "\n");
        }
    }

    free(path);

    for (node *c = n->children; c; c = c->next) {
        int r = save_node(fp, c); // 先寫自己在寫child (preorder)
        if (r) return r;
    }
    return 0;
}

// tree -> 檔案
static int save_all(void) {
    const char *img = image_path();
    if (!img) return 0;

    FILE *fp = fopen(img, "w");
    if (!fp) return -errno;

    int r = save_node(fp, root);
    fflush(fp); // 把user space的buffer內容推到kernel
    int fd = fileno(fp); // 把 FILE *fp 轉成「底層的 file descriptor（整數）」
    if (fd >= 0) fsync(fd); // 把資料從kernel 寫到硬碟
    fclose(fp);
    return r;
}

// 確保路徑存在 不存在就建立
static int ensure_dir_path(const char *path) {
    if (!path || strcmp(path, "/") == 0) return 0;

    char *dup = strdup(path);
    if (!dup) return -ENOMEM;

    node *cur = root;
    char *save = NULL;
    for (char *tok = strtok_r(dup + 1, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        node *child = find_child(cur, tok);
        if (!child) {
            child = new_node(tok, S_IFDIR | 0755);
            if (!child) { free(dup); return -ENOMEM; }
            add_child(cur, child);
        }
        cur = child;
    }

    free(dup);
    return 0;
}

// 文字檔案 變回檔案系統 1.一行一行讀 2.每行依照dir/link/file建立node
static int load_all(void) {
    const char *img = image_path();
    if (!img) return 0;

    FILE *fp = fopen(img, "r");
    if (!fp) return 0;

    if (root) { free_tree(root); root = NULL; }
    if (ensure_root()) { fclose(fp); return -ENOMEM; }

    char *line = NULL;
    size_t cap = 0;

    while (getline(&line, &cap, fp) != -1) {
        size_t L = strlen(line);
        while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = '\0';

        if (strncmp(line, "DIR ", 4) == 0) {
            const char *path = line + 4;
            if (strcmp(path, "/") == 0) continue;

            char *parent = NULL, *base = NULL;
            if (split_parent_base(path, &parent, &base) == 0) {
                ensure_dir_path(parent);
                create_child(path, S_IFDIR | 0755, NULL);
                free(parent);
                free(base);
            }
        } else if (strncmp(line, "LNK ", 4) == 0) {
            char *arrow = strstr(line + 4, " -> ");
            if (!arrow) continue;

            *arrow = '\0';
            const char *path = line + 4;
            const char *target = arrow + 4;

            node *n = NULL;
            char *parent = NULL, *base = NULL;
            if (split_parent_base(path, &parent, &base) == 0) {
                ensure_dir_path(parent);
                if (create_child(path, S_IFLNK | 0777, &n) == 0) {
                    n->linkto = strdup(target);
                    n->size = n->linkto ? (off_t)strlen(n->linkto) : 0;
                }
                free(parent);
                free(base);
            }
        } else if (strncmp(line, "FILE ", 5) == 0) {
            char *p = line + 5;
            char *sp = strrchr(p, ' ');
            if (!sp) continue;

            *sp = '\0';
            const char *path = p;
            long long sz = atoll(sp + 1);

            char *hexline = NULL;
            size_t hcap = 0;
            if (getline(&hexline, &hcap, fp) == -1) hexline = strdup("");
            if (hexline) {
                size_t HL = strlen(hexline);
                while (HL && (hexline[HL - 1] == '\n' || hexline[HL - 1] == '\r')) hexline[--HL] = '\0';
            }

            node *n = NULL;
            char *parent = NULL, *base = NULL;
            if (split_parent_base(path, &parent, &base) == 0) {
                ensure_dir_path(parent);
                if (create_child(path, S_IFREG | 0644, &n) == 0) {
                    n->size = (off_t)sz;
                    if (sz > 0 && hexline) {
                        unsigned char *raw = NULL;
                        size_t raw_n = 0;
                        if (hex_decode(hexline, &raw, &raw_n) == 0) {
                            n->data = malloc(raw_n);
                            if (n->data) {
                                memcpy(n->data, raw, raw_n);
                                n->size = (off_t)raw_n;
                            } else {
                                n->size = 0;
                            }
                            free(raw);
                        } else {
                            n->size = 0;
                        }
                    }
                }
                free(parent);
                free(base);
            }
            free(hexline);
        }
    }

    free(line);
    fclose(fp);
    return 0;
}

// 更新時間並存檔
static void touch_and_save(node *n) {
    if (n) n->mtime = n->ctime = time(NULL); // 把time的值賦予給n->ctime再賦予給n->mtime
    save_all();
}

// 輸入檔案路徑 把資訊寫入到stat (struct stat是POSIX定義好的結構)
static int memfs_getattr(const char *path, struct stat *stbuf) {
    memset(stbuf, 0, sizeof(*stbuf));
    node *n = resolve_path(path);
    if (!n) return -ENOENT;

    stbuf->st_mode  = n->mode;
    stbuf->st_nlink = S_ISDIR(n->mode) ? 2 : 1;
    stbuf->st_uid   = n->uid;
    stbuf->st_gid   = n->gid;
    stbuf->st_size  = n->size;
    stbuf->st_atime = n->atime;
    stbuf->st_mtime = n->mtime;
    stbuf->st_ctime = n->ctime;
    stbuf->st_ino   = (ino_t)(uintptr_t)n;
    return 0;
}

// 列出該目錄下有哪些東西
static int memfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                         off_t offset, struct fuse_file_info *fi) {
    (void)offset;
    (void)fi;

    node *dir = resolve_path(path);
    if (!dir) return -ENOENT;
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;

    filler(buf, ".", NULL, 0);
    filler(buf, "..", NULL, 0);
    for (node *c = dir->children; c; c = c->next)
        filler(buf, c->name, NULL, 0); // 透過filler把名稱填到buffer中
    return 0;
}

// 檢查是否為檔案 更新存取時間
static int memfs_open(const char *path, struct fuse_file_info *fi) {
    (void)fi;
    node *n = resolve_path(path);
    if (!n) return -ENOENT;
    if (!S_ISREG(n->mode)) return -EISDIR;
    n->atime = time(NULL);
    return 0;
}

// 把資料讀出來 (把資料copy到使用者的buffer)
static int memfs_read(const char *path, char *buf, size_t size, off_t offset,
                      struct fuse_file_info *fi) {
    (void)fi;
    node *n = resolve_path(path);
    if (!n) return -ENOENT;
    if (!S_ISREG(n->mode)) return -EISDIR;
    if (offset >= n->size) return 0; // offset == 從哪個位置開始

    size_t avail = (size_t)(n->size - offset); // 剩多少資料可以讀
    size_t nread = size < avail ? size : avail; // 實際要讀多少
    if (nread && n->data) memcpy(buf, n->data + offset, nread); // 從n->data+offset開始讀nread到buf
    n->atime = time(NULL);
    return (int)nread;
}

// 資料寫進filesystem
static int memfs_write(const char *path, const char *buf, size_t size, off_t offset,
                       struct fuse_file_info *fi) {
    (void)fi;
    node *n = resolve_path(path);
    if (!n) return -ENOENT;
    if (!S_ISREG(n->mode)) return -EISDIR;

    off_t end = offset + (off_t)size;
    if (end > n->size) {
        char *newdata = realloc(n->data, (size_t)end);
        if (!newdata && size > 0) return -ENOMEM;

        n->data = newdata;
        if (offset > n->size) // 要寫入的offset比檔案大小大 要補0
            memset(n->data + n->size, 0, (size_t)(offset - n->size)); // 原本資料結尾到 offset 之間的空間全部補成 0
        n->size = end;
    }

    if (size > 0) memcpy(n->data + offset, buf, size); // 把 buf 裡的 size 個 byte 複製到 n->data 的第 offset 個位置開始
    save_all();
    return (int)size;
}

// FUSE create callback，建立一個節點 
static int memfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)fi;
    // 0777是mask為了設定正確的權限
    int r = create_child(path, S_IFREG | (mode & 0777), NULL); // |是 bitwise OR，用來把「檔案型態 + 權限」合在一起 高位存類型、低位存權限
    if (!r) touch_and_save(resolve_path(path));
    return r;
}

// 建立一般檔案node 若傳入 mode 不是 regular file，會強制轉為一般檔案
static int memfs_mknod(const char *path, mode_t mode, dev_t rdev) {
    (void)rdev;
    mode_t m = S_ISREG(mode) ? mode : (S_IFREG | 0644);
    int r = create_child(path, m, NULL);
    if (!r) touch_and_save(resolve_path(path));
    return r;
}

// 創建目錄節點
static int memfs_mkdir(const char *path, mode_t mode) {
    int r = create_child(path, S_IFDIR | (mode & 0777), NULL);
    if (!r) touch_and_save(resolve_path(path));
    return r;
}

// // 把symlink指向的target path複製到使用者buffer 
static int memfs_readlink(const char *path, char *buf, size_t size) {
    node *n = resolve_path(path);
    if (!n) return -ENOENT;
    if (!S_ISLNK(n->mode)) return -EINVAL;

    size_t len = n->linkto ? strlen(n->linkto) : 0;
    if (size == 0) return 0;

    size_t copy = len < size - 1 ? len : size - 1;
    if (copy) memcpy(buf, n->linkto, copy); // 把 n->linkto 裡的資料，複製 copy 個 byte 到 buf
    buf[copy] = '\0';
    n->atime = time(NULL);
    return 0;
}

// 建立一個 symbolic link 節點，並記錄它指向的 target path
static int memfs_symlink(const char *target, const char *linkpath) {
    node *n = NULL;
    int r = create_child(linkpath, S_IFLNK | 0777, &n);
    if (r) return r;

    n->linkto = strdup(target ? target : "");
    if (!n->linkto) return -ENOMEM;
    n->size = (off_t)strlen(n->linkto);

    touch_and_save(n);
    return 0;
}

// 回報整個 filesystem 的容量、檔案數量等統計資訊
static int memfs_statfs(const char *path, struct statvfs *st) {
    (void)path;
    memset(st, 0, sizeof(*st)); // 清空struct

    st->f_bsize = 1;
    st->f_frsize = 1;
    st->f_namemax = 255;
    st->f_files = count_regular_files(root);
    st->f_ffree = 0;
    st->f_blocks = sum_file_bytes(root);
    st->f_bfree = 0;
    st->f_bavail = 0;
    return 0;
}

// mount時初始化
static void *memfs_init(struct fuse_conn_info *conn) {
    (void)conn;
    if (ensure_root()) {
        fprintf(stderr, "memfs: failed to allocate root\n");
        exit(1);
    }
    load_all();
    return NULL;
}

// 卸載時初始化
static void memfs_destroy(void *userdata) {
    (void)userdata;
    save_all();
    free_tree(root);
    root = NULL;
}

// 檔案操作對應到函式
static struct fuse_operations memfs_ops = {
    .init     = memfs_init,
    .destroy  = memfs_destroy,
    .getattr  = memfs_getattr,
    .readdir  = memfs_readdir,
    .statfs   = memfs_statfs,
    .open     = memfs_open,
    .read     = memfs_read,
    .write    = memfs_write,
    .create   = memfs_create,
    .mknod    = memfs_mknod,
    .mkdir    = memfs_mkdir,
    .readlink = memfs_readlink,
    .symlink  = memfs_symlink,
};

int main(int argc, char *argv[]) {
    if (argc >= 2) {
        const char *mp = argv[argc - 1];
        if (mp && mp[0] == '/') {
            char tmp[4096];
            strncpy(tmp, mp, sizeof(tmp) - 1);
            tmp[sizeof(tmp) - 1] = '\0';

            char *slash = strrchr(tmp, '/');
            const char *parent = "/";
            if (slash) {
                if (slash != tmp) {
                    *slash = '\0';
                    parent = tmp;
                }
            }

            char copy[4096];
            strncpy(copy, parent, sizeof(copy) - 1);
            copy[sizeof(copy) - 1] = '\0';

            char *slash2 = strrchr(copy, '/');
            const char *base = (!slash2) ? copy : (slash2[1] ? slash2 + 1 : "root");

            snprintf(backing_path, sizeof(backing_path),
                     "/tmp/memfs_%s.image", base); // 生成 backing image 路徑 拿 mount point 的上一層資料夾名稱，當作 image 名字
        }
    }

    return fuse_main(argc, argv, &memfs_ops, NULL); // 啟動FUSE
}