#define FUSE_USE_VERSION 29  // FUSE 2.9.x

#include <fuse.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdint.h>


static char g_backing_path[4096] = {0};

// 定義此file system 的 data structure
// 此node用來表示一個檔案 資料夾 符號連結（symlink 指向另一個檔案或資料夾）
typedef struct memfs_node {
    char               *name; // 節點名稱
    mode_t              mode; // 檔案形態(檔案/資料夾/符號連結)與權限 
    uid_t               uid; // 檔案的擁有者
    gid_t               gid; // 群組
    time_t              atime, mtime, ctime; // 存取/改變/修改(狀態) 時間
    off_t               size; // 檔案大小或是symlink目標字串長度
    char               *data;      // 檔案內容存放處 若此node是資料夾就為NULL
    char               *linkto;    // symlink 指向的檔案路徑

    struct memfs_node  *parent;    // 指向父節點 用於往上找目錄 NULL for root
    struct memfs_node  *children;  // 若是資料夾 這裡是第一個子節點
    struct memfs_node  *next;      // 同一目錄下 下一個 file/dir
} memfs_node;

static memfs_node *g_root = NULL; // 此檔案系統的根目錄

/* ==========================================
 *              Persistence (simple)
 *   Format (text, one record per line):
 *   DIR  <fullpath>
 *   FILE <fullpath> <size>\n<hex data line>
 *   LNK  <fullpath> -> <target>
 * ========================================== */

 // 實作讓檔案系統如何持久化，也就是把放在記憶體中的檔案系統的檔案寫入到磁碟裡面
 // 寫到硬碟裡要編碼成可儲存的文字格式 從硬碟讀回來時需要解碼函式

// 決定要存在哪裡
static const char *memfs_image_path(void) {
    const char *p = getenv("MEMFS_BACKING_FILE"); // 去系統找有沒有這個環境變數 有的話就回傳字串路徑 沒有就回傳NULL
    if (p && *p) return p;
    if (g_backing_path[0]) return g_backing_path;   // 由 main 設定
    return NULL;                                     // 若沒設定就不持久化
}

// 把原始資料轉換成文字(十六進位) 目的是把原始資料(二進位)轉成文字格式 避免亂碼/格式破壞
static void hex_encode(const unsigned char *in, size_t n, char **out) {
    static const char *hex = "0123456789abcdef";
    *out = (char*)malloc(n*2 + 1);
    if (!*out) return;
    for (size_t i = 0; i < n; ++i) {
        (*out)[2*i]   = hex[(in[i] >> 4) & 0xF];
        (*out)[2*i+1] = hex[in[i] & 0xF];
    }
    (*out)[n*2] = '\0';
}

// 把十六進位字元 轉成實際代表的數字
static int hex_val(char c) {
    if ('0'<=c && c<='9') return c - '0';
    if ('a'<=c && c<='f') return c - 'a' + 10;
    if ('A'<=c && c<='F') return c - 'A' + 10;
    return -1;
}

// 把 hex 文字解回原始 bytes 這是讀檔時用的
static int hex_decode(const char *in, unsigned char **out, size_t *out_n) {
    size_t len = strlen(in);
    if (len % 2) return -1;
    *out = (unsigned char*)malloc(len/2);
    if (!*out) return -1;
    for (size_t i = 0; i < len; i+=2) {
        int hi = hex_val(in[i]);
        int lo = hex_val(in[i+1]);
        if (hi < 0 || lo < 0) { free(*out); return -1; }
        (*out)[i/2] = (unsigned char)((hi<<4) | lo);
    }
    *out_n = len/2;
    return 0;
}

/* ==========================================
 *              Utility helpers
 * ========================================== */

// 建立新節點
static memfs_node *memfs_new_node(const char *name, mode_t mode) {
    memfs_node *n = (memfs_node*)calloc(1, sizeof(*n)); //配置一個node的記憶體空間 把內容全部初始化為0 同時也在heap建立了node物件
    if (!n) return NULL;
    n->name = strdup(name ? name : ""); // name非空的話就把它存到新節點n的name
    n->mode = mode;
    n->uid  = getuid(); // 取得目前使用者的ID
    n->gid  = getgid(); // 取得目前群組的ID
    n->atime = n->mtime = n->ctime = time(NULL);
    return n;
}

// 把子節點加入某個目錄
static void memfs_add_child(memfs_node *dir, memfs_node *child) {
    child->parent = dir;
    child->next = dir->children; // 把child加入到children list最前面 (指向兄弟)
    dir->children = child;
}

// 尋找目錄裡面是否存在某個檔名 回傳該檔名的node
static memfs_node *memfs_find_child(memfs_node *dir, const char *name) {
    for (memfs_node *c = dir->children; c; c = c->next) {
        if (strcmp(c->name, name) == 0) return c;
    }
    return NULL;
}

// 根據一個完整路徑 回傳對應的node指標
static memfs_node *memfs_resolve(const char *path) {
    if (!path || path[0] != '/') return NULL; // 路徑為空 or 不是以絕對路徑開頭就回傳
    if (strcmp(path, "/") == 0) return g_root; // 如果path是要根路徑 直接回傳root

    char *tmp = strdup(path); // 複製字串到tmp 避免修改到原字串
    if (!tmp) return NULL;

    memfs_node *cur = g_root;
    char *saveptr = NULL;
    // 逐層解析目錄名稱 strtok是用來切割字串的函式
    for (char *tok = strtok_r(tmp + 1, "/", &saveptr); tok; tok = strtok_r(NULL, "/", &saveptr)) {
        if (!S_ISDIR(cur->mode)) { cur = NULL; break; }
        cur = memfs_find_child(cur, tok);
        if (!cur) break;
    }
    free(tmp);
    return cur; // 回傳對應的節點
}

// 把一個路徑分成 parent path 跟 filename (/a/b/c.txt parent path:/a/b base out: c.txt)
static int memfs_split_parent_base(const char *path, char **parent_out, char **base_out) {
    if (!path || path[0] != '/') return -EINVAL;
    // 去除尾端連續的 '/'（但保留單獨 "/"）
    size_t L = strlen(path);
    while (L > 1 && path[L-1] == '/') L--;
    char *dup = strndup(path, L);
    if (!dup) return -ENOMEM;

    if (strcmp(dup, "/") == 0) {  // 不能在根目錄本身做 create/mkdir
        free(dup);
        return -EINVAL;
    }

    char *slash = strrchr(dup, '/');
    if (!slash) { free(dup); return -EINVAL; }
    char *base = slash + 1;
    *slash = '\0';
    const char *parent_tmp = (*dup) ? dup : "/";

    if (strlen(base) > 255) { free(dup); return -ENAMETOOLONG; }

    *parent_out = strdup(parent_tmp);
    *base_out   = strdup(base);
    free(dup);
    if (!*parent_out || !*base_out) {
        free(*parent_out); free(*base_out);
        return -ENOMEM;
    }
    return 0;
}

// 根據 node 的 parent 連結，往上回溯整棵樹，把完整路徑組合出來
static char *memfs_build_fullpath(memfs_node *n) {
    // build from node->parent chain, join with '/'
    if (!n) return NULL;
    size_t cap = 16;
    size_t len = 0;
    char *buf = (char*)malloc(cap);
    if (!buf) return NULL;
    buf[0] = '\0';

    // collect names in reverse
    size_t count = 0;
    for (memfs_node *p = n; p; p = p->parent) count++;

    memfs_node **stack = (memfs_node**)malloc(sizeof(memfs_node*) * count);
    if (!stack) { free(buf); return NULL; }
    size_t i = 0;
    for (memfs_node *p = n; p; p = p->parent) stack[i++] = p;

    // stack[count-1] is root
    // start with "/"
    const char *slash = "/";
    size_t need = 1;
    if (len + need + 1 > cap) { cap = (len+need+1)*2; buf = realloc(buf, cap); }
    strcpy(buf, slash);
    len = 1;

    for (ssize_t k = (ssize_t)count-2; k >= 0; --k) { // skip root which has empty name
        const char *nm = stack[k]->name;
        if (nm && *nm) {
            need = strlen(nm) + 1; // '/' + name
            if (len + need + 1 > cap) { cap = (len+need+1)*2; buf = realloc(buf, cap); }
            if (len > 1 && buf[len-1] != '/') { buf[len++] = '/'; buf[len] = '\0'; }
            if (len == 1) { /* already '/' */ }
            if (len == 1 && buf[0] == '/') { /* OK */ }
            if (len > 1 && buf[len-1] != '/') { buf[len++] = '/'; }
            // safer: ensure one slash
            if (len == 1) { /* exactly at "/" */ }
            // Append name
            if (buf[len-1] != '/') { buf[len++] = '/'; }
            // fix double slash: simplify approach
        }
    }

    // The above got messy; let's rebuild simply:
    free(buf);
    size_t total = 1; // starting '/'
    for (ssize_t k = (ssize_t)count-2; k >= 0; --k) total += 1 + strlen(stack[k]->name);
    buf = (char*)malloc(total + 1);
    if (!buf) { free(stack); return NULL; }
    size_t pos = 0;
    buf[pos++] = '/';
    for (ssize_t k = (ssize_t)count-2; k >= 0; --k) {
        size_t nlen = strlen(stack[k]->name);
        if (pos > 1) buf[pos++] = '/';
        memcpy(buf + pos, stack[k]->name, nlen);
        pos += nlen;
    }
    buf[pos] = '\0';
    free(stack);
    return buf;
}

// 遞迴釋放整棵以 n 為根節點的檔案系統樹（包含所有子目錄、檔案、symlink、資料）
static void memfs_free_tree(memfs_node *n) {
    if (!n) return;
    for (memfs_node *c = n->children; c; ) {
        memfs_node *next = c->next;
        memfs_free_tree(c);
        c = next;
    }
    free(n->name);
    free(n->data);
    free(n->linkto);
    free(n);
}

// 統計這棵樹有幾個節點
static size_t memfs_count_nodes(memfs_node *n) {
    if (!n) return 0;
    size_t cnt = 1;
    for (memfs_node *c = n->children; c; c = c->next) cnt += memfs_count_nodes(c);
    return cnt;
}

// 計算整個檔案系統中，所有普通檔案（regular files）的總大小（byte 數合計）
static size_t memfs_sum_file_bytes(memfs_node *n) {
    if (!n) return 0;
    size_t sum = 0;
    if (S_ISREG(n->mode)) sum += (size_t)n->size;
    for (memfs_node *c = n->children; c; c = c->next) sum += memfs_sum_file_bytes(c);
    return sum;
}

// 計算整個系統中，一共有幾個「檔案（file）」加上「符號連結（symlink）」。
static size_t memfs_count_files_and_links(memfs_node *n) {
    if (!n) return 0;
    size_t cnt = 0;
    if (S_ISREG(n->mode) || S_ISLNK(n->mode)) cnt += 1;
    for (memfs_node *c = n->children; c; c = c->next)
        cnt += memfs_count_files_and_links(c);
    return cnt;
}



/* ==========================================
 *           Persistence save/load
 * ========================================== */

 // 儲存「單一節點」及其子節點
static int memfs_save_node(FILE *fp, memfs_node *n) {
    if (!n) return 0;
    // compute full path
    char *path = memfs_build_fullpath(n);
    if (!path) return -ENOMEM;

    if (S_ISDIR(n->mode)) {
        fprintf(fp, "DIR %s\n", path);
    } else if (S_ISLNK(n->mode)) {
        fprintf(fp, "LNK %s -> %s\n", path, n->linkto ? n->linkto : "");
    } else if (S_ISREG(n->mode)) {
        fprintf(fp, "FILE %s %lld\n", path, (long long)n->size);
        if (n->size > 0 && n->data) {
            char *hex = NULL;
            hex_encode((unsigned char*)n->data, (size_t)n->size, &hex);
            if (!hex) { free(path); return -ENOMEM; }
            fprintf(fp, "%s\n", hex);
            free(hex);
        } else {
            fprintf(fp, "\n");
        }
    }
    free(path);

    for (memfs_node *c = n->children; c; c = c->next) {
        int r = memfs_save_node(fp, c);
        if (r) return r;
    }
    return 0;
}

// 儲存整棵樹 也就是整個檔案系統
static int memfs_save_all(void) {
    const char *img = memfs_image_path();
    if (!img) return 0;
    FILE *fp = fopen(img, "w");
    if (!fp) return -errno;

    int r = memfs_save_node(fp, g_root);
    fflush(fp);
    int fd = fileno(fp);
    if (fd >= 0) fsync(fd);   // 關鍵：確保落盤
    fclose(fp);
    return r;
}

// 確保整個檔案系統有跟目錄
static int memfs_ensure_root(void) {
    if (!g_root) {
        g_root = memfs_new_node("", S_IFDIR | 0755);
        if (!g_root) return -ENOMEM;
    }
    return 0;
}

// 確保某個路徑的上層資料夾都存在，如果不存在就自動建立
static int memfs_make_parents(const char *parent_path) {
    // create intermediate directories if missing (for robustness)
    if (!parent_path || strcmp(parent_path, "/") == 0) return 0;
    char *dup = strdup(parent_path);
    if (!dup) return -ENOMEM;

    //char build[4096] = "/";
    char *saveptr = NULL;
    char *tok = strtok_r(dup + 1, "/", &saveptr);
    memfs_node *cur = g_root;
    while (tok) {
        memfs_node *child = memfs_find_child(cur, tok);
        if (!child) {
            // create dir
            memfs_node *d = memfs_new_node(tok, S_IFDIR | 0755);
            if (!d) { free(dup); return -ENOMEM; }
            memfs_add_child(cur, d);
            cur = d;
        } else {
            cur = child;
        }
        tok = strtok_r(NULL, "/", &saveptr);
    }
    free(dup);
    return 0;
}

// 在某個目錄下，建立一個新的檔案/資料夾/符號連結節點
static int memfs_create_at(const char *parent_path, const char *base, mode_t mode, memfs_node **out) {
    memfs_node *parent = memfs_resolve(parent_path);
    if (!parent) return -ENOENT;
    if (!S_ISDIR(parent->mode)) return -ENOTDIR;
    if (memfs_find_child(parent, base)) return -EEXIST;

    memfs_node *n = memfs_new_node(base, mode);
    if (!n) return -ENOMEM;
    memfs_add_child(parent, n);
    if (out) *out = n;
    return 0;
}

// 從硬碟上的「持久化映像檔」把整個記憶體檔案系統載回來，重建樹狀結構與檔案內容
static int memfs_load_all(void) {
    const char *img = memfs_image_path();
    if (!img) return 0;    
    FILE *fp = fopen(img, "r");
    if (!fp) return 0; // no image yet, start fresh

    // fresh tree
    if (g_root) { memfs_free_tree(g_root); g_root = NULL; }
    if (memfs_ensure_root()) { fclose(fp); return -ENOMEM; }

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;

    while ((nread = getline(&line, &cap, fp)) != -1) {
        if (nread > 0 && (line[nread-1] == '\n' || line[nread-1] == '\r')) line[nread-1] = '\0';
        if (strncmp(line, "DIR ", 4) == 0) {
            const char *path = line + 4;
            if (strcmp(path, "/") == 0) continue; // root exists
            char *parent, *base;
            if (memfs_split_parent_base(path, &parent, &base) == 0) {
                memfs_make_parents(parent);
                memfs_create_at(parent, base, S_IFDIR | 0755, NULL);
                free(parent); free(base);
            }
        } else if (strncmp(line, "LNK ", 4) == 0) {
            // format: LNK <fullpath> -> <target>
            char *arrow = strstr(line + 4, " -> ");
            if (!arrow) continue;
            *arrow = '\0';
            const char *path = line + 4;
            const char *target = arrow + 4;
            char *parent, *base;
            if (memfs_split_parent_base(path, &parent, &base) == 0) {
                memfs_make_parents(parent);
                memfs_node *n = NULL;
                if (memfs_create_at(parent, base, S_IFLNK | 0777, &n) == 0) {
                    n->linkto = strdup(target);
                    n->size = n->linkto ? (off_t)strlen(n->linkto) : 0;
                }
                free(parent); free(base);
            }
        } else if (strncmp(line, "FILE ", 5) == 0) {
            // FILE <path> <size>
            char *p = line + 5;
            char *sp = strrchr(p, ' ');
            if (!sp) continue;
            *sp = '\0';
            const char *path = p;
            long long sz = atoll(sp + 1);

            // next line is hex data (possibly empty)
            char *hexline = NULL;
            size_t hcap = 0;
            ssize_t hread = getline(&hexline, &hcap, fp);
            if (hread > 0 && (hexline[hread-1] == '\n' || hexline[hread-1] == '\r')) hexline[hread-1] = '\0';

            char *parent, *base;
            if (memfs_split_parent_base(path, &parent, &base) == 0) {
                memfs_make_parents(parent);
                memfs_node *n = NULL;
                if (memfs_create_at(parent, base, S_IFREG | 0644, &n) == 0) {
                    n->size = (off_t)sz;
                    if (sz > 0 && hexline) {
                        unsigned char *raw = NULL; size_t raw_n = 0;
                        if (hex_decode(hexline, &raw, &raw_n) == 0) {
                            n->data = (char*)malloc(raw_n);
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
                free(parent); free(base);
            }
            free(hexline);
        }
    }
    free(line);
    fclose(fp);
    return 0;
}

// 更新節點時間 ＋ 立即保存到硬碟
static void memfs_touch_and_save(memfs_node *n) {
    if (n) n->mtime = n->ctime = time(NULL);
    memfs_save_all(); // best-effort;忽略錯誤
}

// 主要功能實作

// 根據path找到對應的檔案(節點)的stat給系統使用
static int memfs_getattr(const char *path, struct stat *stbuf) {
    memset(stbuf, 0, sizeof(*stbuf)); // 將stbuf這塊記憶體位址的值都變成0
    memfs_node *n = memfs_resolve(path); // 根據路徑回傳對應的node指標
    if (!n) return -ENOENT; // Error NO ENTry 找不到這個檔案或目錄

    stbuf->st_mode  = n->mode; // 包含檔案型態+權限 (如S_IFDIR | 0755)
    stbuf->st_nlink = S_ISDIR(n->mode) ? 2 : 1; // 資料夾有兩個硬連結 (自己和父目錄指向的)
    stbuf->st_uid   = n->uid;
    stbuf->st_gid   = n->gid;
    stbuf->st_size  = n->size;
    stbuf->st_atime = n->atime;
    stbuf->st_mtime = n->mtime;
    stbuf->st_ctime = n->ctime;
    stbuf->st_ino   = (ino_t)(uintptr_t)n; // simple and unique in-process
    return 0;
}

// 回傳指定目錄下的所有子項目 （輸入ls指令會對應到這個函式)
static int memfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                         off_t offset, struct fuse_file_info *fi) {
    (void) offset; (void) fi;
    memfs_node *dir = memfs_resolve(path); // 根據路徑回傳對應的node指標
    if (!dir) return -ENOENT; // 沒這個目錄就回傳失敗
    if (!S_ISDIR(dir->mode)) return -ENOTDIR; // 如果不是目錄就回傳失敗

    
    filler(buf, ".",  NULL, 0); // 把自己加入到結果(即最後要顯示的)
    filler(buf, "..", NULL, 0); // 把上一層目錄加到結果
    for (memfs_node *c = dir->children; c; c = c->next) {
        filler(buf, c->name, NULL, 0); // 把該目錄的所有子節點也就是檔案 加到結果
    }
    // 經過filter後FUSE會回傳給ls 之後螢幕就會輸出結果的內容
    return 0;
}

// 負責確認檔案存在、型態正確，更新時間
static int memfs_open(const char *path, struct fuse_file_info *fi) {
    (void)fi; // fi 是 FUSE 傳進來的檔案資訊（flags、file handle 等） 這裡暫時沒用到，所以 (void)fi 用來避免 compiler 警告
    memfs_node *n = memfs_resolve(path); // 根據路徑回傳對應的node指標
    if (!n) return -ENOENT;
    if (!S_ISREG(n->mode)) return -EISDIR; // 檢查是否打開的是一個正規檔案 (reglur file)
    n->atime = time(NULL); // 拿到從過去某個時間點到現在的秒數 (即可以轉成現在的時間)
    return 0;
}

// 從指定的路徑中讀取資料 複製到 FUSE buffer 並回傳實際讀取的位元組數
// buf 資料要填進去的地方 size是希望使用者讀取幾個bytes offset是從檔案的第幾個位元開始讀
static int memfs_read(const char *path, char *buf, size_t size, off_t offset,
                      struct fuse_file_info *fi) {
    (void)fi; // 暫時沒用到 忽略
    memfs_node *n = memfs_resolve(path); // 利用路徑找到這個檔案的節點
    if (!n) return -ENOENT;
    if (!S_ISREG(n->mode)) return -EISDIR;

    if ((off_t)offset >= n->size) return 0; // 判斷讀取位置是否超過檔案大小
    size_t avail = (size_t)(n->size - offset); // avail紀錄還有多少bytes可以讀
    size_t tocpy = size < avail ? size : avail; // 哪個比較小就讀哪個 避免超出
    if (tocpy && n->data) memcpy(buf, n->data + offset, tocpy); // 把記憶體節點中的資料搬到buf
    n->atime = time(NULL);
    return (int)tocpy;
}


// 把使用者寫入的資料(buf)存到檔案節點中 並存到硬碟
// path 路徑 buf 資料來源 size 寫入幾個位元組 offset從檔案的第幾個位元組開始寫
static int memfs_write(const char *path, const char *buf, size_t size, off_t offset,
                       struct fuse_file_info *fi) {
    (void)fi;
    memfs_node *n = memfs_resolve(path); // 取得該路徑的節點
    if (!n) return -ENOENT;
    if (!S_ISREG(n->mode)) return -EISDIR; // 確認是否為正規檔案

    off_t end = offset + (off_t)size; // 計算寫入後檔案的最終大小
    if (end > n->size) { // 比原本的檔案大 需要增加記憶體
        char *newdata = (char*)realloc(n->data, (size_t)end); // 將原始資料大小擴增到end
        if (!newdata && size > 0) return -ENOMEM;
        n->data = newdata;
        
        // 如果offset大於目前的size就 代表中間是空的要補0 
        // 系統允許寫到後面超出記憶體大小的地方
        if (offset > n->size) {
            // 從p1的位置開始填p3個0
            memset(n->data + n->size, 0, (size_t)(offset - n->size));
        }
        n->size = end; // 更新
    }

    if (size > 0) memcpy(n->data + offset, buf, size); // 將要寫入的內容複製到該寫入的位置
    n->mtime = n->ctime = time(NULL); // inode metadata（如 size、內容）改變 所以 ctime 也更新
    memfs_save_all(); // 儲存整個檔案系統 原因是這樣實作簡單
    return (int)size; // 回傳寫入幾個位元組
}

// 建立新檔案
static int memfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    (void)fi;
    char *parent = NULL, *base = NULL;
    int r = memfs_split_parent_base(path, &parent, &base); // 把路徑分成parent跟base
    if (r) return r;

    memfs_node *p = memfs_resolve(parent); //拿到parent資料夾的節點
    // 失敗跟不是目錄都要free後再return
    if (!p) { free(parent); free(base); return -ENOENT; }
    if (!S_ISDIR(p->mode)) { free(parent); free(base); return -ENOTDIR; }
    // 尋找有沒有同名檔案 有就回傳錯誤
    if (memfs_find_child(p, base)) { free(parent); free(base); return -EEXIST; }
    // 建立新節點 
    // S_IFREG用來表示這是一個普通檔案 
    memfs_node *n = memfs_new_node(base, S_IFREG | (mode & 0777));
    if (!n) { free(parent); free(base); return -ENOMEM; }
    // 把新節點加到parent的目錄
    memfs_add_child(p, n);
    // 更新節點時間 ＋ 立即保存到硬碟
    memfs_touch_and_save(n);

    free(parent); free(base);
    return 0;
}

// 在這實作中 功能跟create一樣
static int memfs_mknod(const char *path, mode_t mode, dev_t rdev) {
    (void)rdev;
   
    char *parent = NULL, *base = NULL;
    int r = memfs_split_parent_base(path, &parent, &base); // 把路徑分成parent跟base
    if (r) return r;

    memfs_node *p = memfs_resolve(parent);
    if (!p) { free(parent); free(base); return -ENOENT; }
    if (!S_ISDIR(p->mode)) { free(parent); free(base); return -ENOTDIR; }
    // 尋找有沒有同名檔案 有就回傳錯誤
    if (memfs_find_child(p, base)) { free(parent); free(base); return -EEXIST; }

    // 強制轉成 regular file
    mode_t m = S_ISREG(mode) ? mode : (S_IFREG | 0644); // 檢查是否為一般檔案 是的話就保留 不是的話就做後面的設定
    // 建立新節點
    memfs_node *n = memfs_new_node(base, (m & 0170000) ? m : (S_IFREG | (m & 0777)));
    if (!n) { free(parent); free(base); return -ENOMEM; }
    // 把新節點加到parent的目錄
    memfs_add_child(p, n);
    // 更新節點時間 ＋ 立即保存到硬碟
    memfs_touch_and_save(n);
    // 在memfs_split_parent_base函式裡有呼叫strdup 這個函式會memory alloc
    free(parent); free(base);
    return 0;
}

// 建立目錄
static int memfs_mkdir(const char *path, mode_t mode) {
    if (!g_root) { // 確保根目錄存在
        int rr = memfs_ensure_root();
        if (rr) return rr;
    }
    char *parent = NULL, *base = NULL;
    int r = memfs_split_parent_base(path, &parent, &base); // 把路徑分成parent跟base
    if (r) return r;

    memfs_node *p = memfs_resolve(parent); // 獲得parent的節點
    if (!p) { free(parent); free(base); return -ENOENT; }
    // 如果p不是目錄就會return
    if (!S_ISDIR(p->mode)) { free(parent); free(base); return -ENOTDIR; }
    // 檢查是否有同名的資料
    if (memfs_find_child(p, base)) { free(parent); free(base); return -EEXIST; }
    // 建立新節點並設立權限
    memfs_node *n = memfs_new_node(base, S_IFDIR | (mode & 0777));
    if (!n) { free(parent); free(base); return -ENOMEM; }
    memfs_add_child(p, n);
    memfs_touch_and_save(n);
    // 更新節點時間 ＋ 立即保存到硬碟
    free(parent); free(base);
    return 0;
}

// 讀取符號連結內容：
// 用來處理readlink("/some/link", buf, size)這個 sys call
// 將符號連結本身存的「目標路徑字串」複製到 buf 中
// path 參數是符號連結的路徑 而不是它所指向的真實檔案
// size是buf放的最大位元組數 避免超出上限
static int memfs_readlink(const char *path, char *buf, size_t size) {
    memfs_node *n = memfs_resolve(path); // 獲取link的node
    if (!n) return -ENOENT;
    if (!S_ISLNK(n->mode)) return -EINVAL;
    // 取得目標路徑(link指向的路徑)字串長度
    size_t len = n->linkto ? strlen(n->linkto) : 0;
    if (size == 0) return 0;
    // 決定要複製的長度 len較小就用len 否則就size
    size_t tocpy = len < (size - 1) ? len : (size - 1);
    if (tocpy) memcpy(buf, n->linkto, tocpy);
    // 加上結尾符號
    buf[tocpy] = '\0';
    n->atime = time(NULL);
    return 0;
}

// 建立符號連結
// target 連結的目標
// linkpath 符號連結的名字
static int memfs_symlink(const char *target, const char *linkpath) {
    char *parent = NULL, *base = NULL;
    int r = memfs_split_parent_base(linkpath, &parent, &base); //把路徑分成parent base
    if (r) return r;

    memfs_node *p = memfs_resolve(parent);
    if (!p) { free(parent); free(base); return -ENOENT; }
    if (!S_ISDIR(p->mode)) { free(parent); free(base); return -ENOTDIR; }
    if (memfs_find_child(p, base)) { free(parent); free(base); return -EEXIST; }

    memfs_node *n = memfs_new_node(base, S_IFLNK | 0777);
    if (!n) { free(parent); free(base); return -ENOMEM; }
    n->linkto = strdup(target ? target : ""); // 設定指向的內容
    n->size = n->linkto ? (off_t)strlen(n->linkto) : 0; // size就是路徑的字元數量
    
    // 把新節點加到parent的目錄
    memfs_add_child(p, n);
    // 更新節點時間 ＋ 立即保存到硬碟
    memfs_touch_and_save(n);

    free(parent); free(base);
    return 0;
}

// 計算整個檔案系統中有多少一般檔案
static size_t memfs_count_regular_files(memfs_node *n) {
    if (!n) return 0;
    size_t cnt = 0;
    if (S_ISREG(n->mode)) cnt += 1;
    for (memfs_node *c = n->children; c; c = c->next)
        cnt += memfs_count_regular_files(c);
    return cnt;
}

// 檔案系統的整體資訊（使用量、容量、檔案數量）
// st是這個函式要更新的
static int memfs_statfs(const char *path, struct statvfs *st) {
    (void) path;
    memset(st, 0, sizeof(*st));

    st->f_namemax = 255; // 檔案名稱最大 255 字元

    // 讓 "f_blocks == 使用的位元組數"
    st->f_bsize  = 1; // 基本 block 大小
    st->f_frsize = 1; // 實際使用的 block 大小

    // 只計一般檔（不含目錄與 symlink）
    size_t nfiles = memfs_count_regular_files(g_root);
    st->f_files = nfiles;
    st->f_ffree = 0; // 沒有可用節點數 (因為是 in-memory）

    // 檔案資料總 bytes（不四捨五入）
    size_t bytes = memfs_sum_file_bytes(g_root);
    st->f_blocks = bytes; // 用了多少 block 1byt=1block
    st->f_bfree  = 0; // 可用block
    st->f_bavail = 0; // 非root可用block

    return 0;
}





/* ==========================================
 *               FUSE init/destroy
 * ========================================== */

static void *memfs_init(struct fuse_conn_info *conn) {
    (void)conn;
    if (memfs_ensure_root()) { //// 確保整個檔案系統有跟目錄
        fprintf(stderr, "memfs: failed to allocate root\n");
        exit(1);
    }
 
    memfs_load_all(); // 嘗試從硬碟載入先前儲存的檔案系統 (如果有的話)
    return NULL;
}

static void memfs_destroy(void *userdata) {
    (void)userdata;
    memfs_save_all(); // 將記憶體中的檔案系統寫回磁碟
    // optional: free tree
    memfs_free_tree(g_root); // 釋放所有節點的記憶體

    g_root = NULL; // 清空全域指標，避免懸掛指標
}

// static int memfs_detach_child(memfs_node *parent, memfs_node *victim) {
//     if (!parent || !victim) return -EINVAL;
//     memfs_node **pp = &parent->children;
//     while (*pp) {
//         if (*pp == victim) {
//             *pp = victim->next;
//             victim->parent = NULL;
//             victim->next = NULL;
//             return 0;
//         }
//         pp = &((*pp)->next);
//     }
//     return -ENOENT;
// }

// static int memfs_dir_empty(memfs_node *dir) {
//     return dir && S_ISDIR(dir->mode) && dir->children == NULL;
// }




// 告訴FUSE我的檔案系統有哪些功能 每一個功能要呼叫哪個函式去實作
static struct fuse_operations memfs_ops = {
    .init     = memfs_init,
    .destroy  = memfs_destroy,

    .getattr  = memfs_getattr,
    .readdir  = memfs_readdir,
    .statfs   = memfs_statfs,

    .open     = memfs_open,
    .read     = memfs_read,
    .write    = memfs_write,
    // 建立檔案和建立資料夾的邏輯本質上是一樣的，只是節點型別（mode）不同
    .create   = memfs_create,
    .mknod    = memfs_mknod,
    .mkdir    = memfs_mkdir,
    .readlink = memfs_readlink,
    .symlink  = memfs_symlink,

};

int main(int argc, char *argv[]) {
    // 你也可以額外插入 "-o", "fsname=memfs" 到 argv 中
    if (argc >= 2) {
        // 取得掛載路徑 /mnt/memfs
        const char *mp = argv[argc - 1]; // FUSE 形式通常最後一個參數是 mountpoint
        if (mp && mp[0] == '/') {
            char tmp[4096]; 
            strncpy(tmp, mp, sizeof(tmp)-1); // 將掛載路徑複製到tmp /mnt/memfs
            tmp[sizeof(tmp)-1] = '\0';
            // 取父資料夾
            char *slash = strrchr(tmp, '/'); // 從tmp字串中找出「最後一個出現的 '/' 字元」的位置
            if (slash && slash != tmp) {
                // 原本  /mnt/memfs\0  改成 /mnt\0 後面的memfs還在 只是因為遇到結束字元
                *slash = '\0'; // 把那個位置改成 '\0'
                // 此時tmp是 /mnt 
                // 利用下面函式組成字串 /mnt/memfs.image 存到 g_backing_path sizeof(g_backing_path)是保證寫入長度不會超過這個空間
                snprintf(g_backing_path, sizeof(g_backing_path), "%s/%s", tmp, "memfs.image");
            } else {
                // mountpoint 就在根目錄底下，放 /memfs.image（很少見，但保底）
                snprintf(g_backing_path, sizeof(g_backing_path), "/memfs.image");
            }
        }
    }
    return fuse_main(argc, argv, &memfs_ops, NULL);
}
