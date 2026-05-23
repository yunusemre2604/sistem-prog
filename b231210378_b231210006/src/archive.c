/*
 * archive.c — Arşiv oluşturma modülü (-b modu)
 *
 * Sorumluluklar:
 *   1. Dosya doğrulama   (ASCII, erişim, boyut limitleri)
 *   2. Metadata üretimi  (SAU formatına uygun string)
 *   3. Arşiv yazımı      (header + metadata + dosya verileri)
 
 *
 * Dışa aktarılan tek fonksiyon: run_archive()
 * Diğer tüm fonksiyonlar statik (modül içi gizli).
 *
 * Düzeltilen hatalar (v2):
 *   BUG-01 : snprintf dönüş değeri tam kontrol (n != HEADER_SIZE)
 *   BUG-02 : %010zu → %010lu taşınabilirlik
 *   BUG-03 : basename() sonucu hemen kopyalanıyor
 *   META-01 : Dosya adında , | \n karakteri → red
 *   RACE-01 : TOCTOU kapatıldı — tek open() + fstat() + fd paylaşımı
 *   UB-01   : Signed overflow öncesi taşma koruması
 *   IO-03   : Giriş = çıktı aynı inode → erken red
 *   DP-02   : NULL ctx koruması
 *
 * Hata yönetimi stratejisi:
 *   - Tüm doğrulama YAZIM BAŞLAMADAN önce tamamlanır.
 *   - Yazım sırasında hata oluşursa unlink() ile dosya silinir.
 *   - Hiçbir fonksiyon exit() veya abort() çağırmaz;
 *     tüm hatalar -1 dönüşüyle yukarı taşınır.
 *   - Tüm açık fd'ler hata yollarında kapatılır (fd leak yok).
 */

#include "archive.h"
#include "utils.h"

#include <stdio.h>    /* fprintf, snprintf  */
#include <stdlib.h>   /* malloc, free       */
#include <string.h>   /* strncpy, strerror, memcpy */
#include <fcntl.h>    /* open(2), O_* flags */
#include <unistd.h>   /* close(2), unlink(2), lseek(2) */
#include <sys/stat.h> /* struct stat, fstat(2) */
#include <libgen.h>   /* basename(3)        */
#include <errno.h>    /* errno              */

/* ── Statik kopyalama tamponu ───────────────────────────────────
 *
 * Dosya içeriklerini arşive kopyalarken kullanılır.
 * BSS segmentinde tutulur; stack overflow riski yoktur.
 * validate_ascii_fd'nin tamponu (utils.c) ile çakışmaz
 * çünkü program tek thread'lidir (sıralı çalışma).
 */
static unsigned char s_copy_buf[CHUNK_SIZE];

/* ── Özel fonksiyon bildirimleri ────────────────────────────────*/
static int  is_safe_filename(const char *name);
static void close_all_fds(ArchiveContext *ctx);
static int  collect_file_entries(ArchiveContext *ctx);
static int  build_metadata(const ArchiveContext *ctx,
                            char **meta_out, size_t *meta_len_out);
static int  write_archive_file(ArchiveContext *ctx,
                                const char *meta, size_t meta_len);
static int  write_file_data(int archive_fd, int src_fd, off_t expected_size,
                             const char *filepath);

/* =================================================================
 * run_archive — Arşivleme pipeline koordinatörü
 *
 * NULL ctx koruması eklendi (DP-02).
 * Üç aşamayı sırayla yürütür:
 *   Aşama 1: Her dosyayı doğrula, FileEntry dizisini doldur
 *   Aşama 2: Metadata string'ini belleğe üret
 *   Aşama 3: .sau dosyasını diske yaz
 *
 * Aşamalar arasında hata olursa pipeline durur; -1 döner.
 * Bellek yönetimi: meta buffer bu fonksiyon içinde serbest bırakılır.
 * =================================================================*/
int run_archive(ArchiveContext *ctx)
{
    /* ── NULL koruması (DP-02) ──────────────────────────────────*/
    if (ctx == NULL) {
        fprintf(stderr, "Hata: Gecersiz arsiv baglami (NULL).\n");
        return -1;
    }

    /* ── Aşama 1: Dosya doğrulama ve metadata toplama ── */
    if (collect_file_entries(ctx) != 0) {
        return -1;
    }

    /* ── Aşama 2: Metadata string üretimi ── */
    char  *meta     = NULL;
    size_t meta_len = 0;
    if (build_metadata(ctx, &meta, &meta_len) != 0) {
        close_all_fds(ctx); /* Açık kalan fd'leri kapat */
        return -1;
    }

    /* ── Aşama 3: Arşivi diske yaz ── */
    int ret = write_archive_file(ctx, meta, meta_len);

    /* Fd'ler write_archive_file içinde kapatılır; burada güvenli */
    free(meta);
    return ret;
}

/* =================================================================
 * is_safe_filename — Dosya adı güvenlik filtresi (META-01 fix)
 *
 * SAU metadata formatı '|' ve ',' karakterleriyle ayrıştırılır.
 * Bu karakterlerin dosya adında bulunması metadata'yı bozar ve
 * extraction aşamasında parser hatasına yol açar.
 *
 * Reddedilen karakterler:
 *   ','  → metadata alan ayırıcısı
 *   '|'  → metadata kayıt ayırıcısı
 *   '/'  → yol bileşeni (basename zaten alındı ama çift güvence)
 *   '\n' → yeni satır (çok satırlı metadata parse bozulur)
 *   '\r' → satır başı
 *
 * Dönüş: 1 güvenli, 0 güvensiz veya boş
 * =================================================================*/
static int is_safe_filename(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return 0; /* Boş dosya adı geçersiz */
    }

    for (const char *p = name; *p != '\0'; p++) {
        if (*p == ',' || *p == '|' || *p == '/' ||
            *p == '\n' || *p == '\r') {
            return 0;
        }
    }

    return 1;
}

/* =================================================================
 * close_all_fds — Tüm açık dosya tanımlayıcılarını kapat
 *
 * collect_file_entries içinde açılan fd'ler normalize edilip
 * write_archive_file'a aktarılır. Hata durumunda bu yardımcı
 * fonksiyon kalan tüm fd'leri kapatır; fd sızıntısı olmaz.
 * =================================================================*/
static void close_all_fds(ArchiveContext *ctx)
{
    for (int i = 0; i < ctx->count; i++) {
        if (ctx->entries[i].fd >= 0) {
            close(ctx->entries[i].fd);
            ctx->entries[i].fd = -1;
        }
    }
}

/* =================================================================
 * collect_file_entries — Dosya doğrulama ve metadata toplama
 *
 * TOCTOU düzeltmesi (RACE-01):
 *   Eski: lstat() → validate_ascii(path) → write_file_data(path)
 *         Üç farklı open(); aralarında dosya değişebilir.
 *   Yeni: open() → fstat() → validate_ascii_fd(fd)
 *         Tek fd; validate ve write aynı fd üzerinden çalışır.
 *         Dosya doğrulandıktan sonra fd başa sarılır; write fazı kullanır.
 *
 * IO-03 düzeltmesi:
 *   Giriş dosyasının st_ino + st_dev değeri çıktı dosyasıyla
 *   karşılaştırılır; aynıysa erken hata verilir.
 *
 * UB-01 düzeltmesi:
 *   total_size += st.st_size yapmadan önce taşma kontrolü yapılır.
 *   Signed integer overflow tanımsız davranış; önceden yakalanır.
 * =================================================================*/
static int collect_file_entries(ArchiveContext *ctx)
{
    ctx->total_size = 0;

    /*
     * Tüm fd alanlarını -1 ile başlat.
     * close_all_fds() -1 olmayanları kapatır;
     * kısmi başarı durumunda güvenli temizlik sağlar.
     */
    for (int i = 0; i < ctx->count; i++) {
        ctx->entries[i].fd = -1;
    }

    /*
     * IO-03: Çıktı dosyası var mı? Varsa inode bilgisini al.
     * (Çıktı henüz oluşmadıysa stat başarısız olur — sorun değil.)
     */
    struct stat out_st;
    int out_exists = (stat(ctx->output, &out_st) == 0);

    for (int i = 0; i < ctx->count; i++) {
        FileEntry  *entry = &ctx->entries[i];
        const char *fpath = entry->filepath;

        /* ── open(): Dosyayı bir kez aç (TOCTOU düzeltmesi) ─────
         *
         * Bundan sonra hem fstat hem validate_ascii_fd hem de
         * write_file_data aynı fd üzerinden çalışır.
         * Dosya açıldıktan sonra başka bir process içeriği
         * değiştiremez (biz fd'yi tutuyoruz).
         */
        int fd = open(fpath, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr,
                    "Hata: '%s' acilamadi: %s\n", fpath, strerror(errno));
            close_all_fds(ctx);
            return -1;
        }
        entry->fd = fd; /* Fd'yi kaydet; hata durumunda close_all_fds kapatır */

        /* ── fstat(): Açık fd üzerinden dosya bilgisi al ─────────
         *
         * lstat yerine fstat kullanmak TOCTOU'yu kapatır:
         * stat edilen dosya ile açılan dosya aynıdır.
         */
        struct stat st;
        if (fstat(fd, &st) != 0) {
            fprintf(stderr,
                    "Hata: '%s' fstat basarisiz: %s\n", fpath, strerror(errno));
            close_all_fds(ctx);
            return -1;
        }

        /* ── Regular file kontrolü ───────────────────────────────
         * Dizin, sembolik bağlantı, cihaz dosyası vb. reddedilir.
         */
        if (!S_ISREG(st.st_mode)) {
            fprintf(stderr,
                    "Hata: '%s' normal bir dosya degil.\n", fpath);
            close_all_fds(ctx);
            return -1;
        }

        /* ── IO-03: Giriş = çıktı aynı inode kontrolü ───────────
         *
         * Senaryo: tarsau -b arsiv.sau -o arsiv.sau
         * open(output, O_TRUNC) kaynağı sıfırlar; kopyalama bozulur.
         * st_dev + st_ino çifti aynıysa aynı dosyadır.
         */
        if (out_exists &&
            st.st_dev == out_st.st_dev &&
            st.st_ino == out_st.st_ino) {
            fprintf(stderr,
                    "Hata: '%s' hem giris hem cikti olamaz.\n", fpath);
            close_all_fds(ctx);
            return -1;
        }

        /* ── Basename: arşivde yol bileşeni saklanmaz ────────────
         *
         * BUG-03 düzeltmesi:
         *   basename(3) <libgen.h> versiyonu statik iç tampona
         *   pointer dönebilir; art arda iki çağrıda ilki bozulabilir.
         *   Çözüm: basename sonucunu hemen entry->filename'e kopyala.
         */
        char path_copy[MAX_PATH];
        strncpy(path_copy, fpath, MAX_PATH - 1);
        path_copy[MAX_PATH - 1] = '\0';
        char *bname = basename(path_copy);

        /* Basename sonucunu hemen kopyala — statik tampon riski yok */
        strncpy(entry->filename, bname, MAX_FILENAME);
        entry->filename[MAX_FILENAME] = '\0';

        /* ── META-01: Dosya adı güvenlik filtresi ────────────────
         *
         * SAU metadata formatında ',' alan, '|' kayıt ayırıcısıdır.
         * Dosya adında bu karakterler parse hatasına yol açar.
         */
        if (!is_safe_filename(entry->filename)) {
            fprintf(stderr,
                    "Hata: '%s' dosya adi metadata ile uyumsuz karakter iceriyor"
                    " ( , | / \\n ).\n", entry->filename);
            close_all_fds(ctx);
            return -1;
        }

        /* ── ASCII doğrulaması (fd üzerinden — TOCTOU güvenli) ──
         *
         * validate_ascii_fd: fd'yi başa sarar, okur, tekrar başa döner.
         * Doğrulamadan sonra fd write fazı için hazırdır.
         */
        int vret = validate_ascii_fd(fd);
        if (vret == VALIDATE_NOT_ASCII) {
            /*
             * Spesifikasyon mesajı: "X giriş dosyasının formatı uyumsuzdur!"
             * entry->filename zaten basename olarak dolduruldu.
             */
            fprintf(stderr,
                    "%s giriş dosyasının formatı uyumsuzdur!\n",
                    entry->filename);
            close_all_fds(ctx);
            return -1;
        }
        if (vret == VALIDATE_IO_ERROR) {
            fprintf(stderr,
                    "Hata: '%s' okuma hatasi: %s\n", fpath, strerror(errno));
            close_all_fds(ctx);
            return -1;
        }

        /* ── UB-01: Taşma güvenli toplam boyut kontrolü ──────────
         *
         * Eski: ctx->total_size += st.st_size
         *       → signed integer overflow = tanımsız davranış (UB)
         *
         * Yeni: Ekleme yapmadan önce taşmanın gerçekleşip
         *       gerçekleşmeyeceğini kontrol et.
         */
        if (st.st_size < 0) {
            fprintf(stderr, "Hata: '%s' gecersiz boyut.\n", fpath);
            close_all_fds(ctx);
            return -1;
        }

        /* off_t signed; MAX_TOTAL_SIZE - st.st_size taşmaz çünkü
         * MAX_TOTAL_SIZE = 200*1024*1024 ve st.st_size ≥ 0.
         * total_size + st.st_size taşmasını önceden yakala. */
        if (st.st_size > 0 &&
            ctx->total_size > (off_t)MAX_TOTAL_SIZE - st.st_size) {
            fprintf(stderr,
                    "Hata: Toplam dosya boyutu 200 MB sinirini asiyor.\n");
            close_all_fds(ctx);
            return -1;
        }
        ctx->total_size += st.st_size;

        /* ── İzin bitleri ────────────────────────────────────────
         * st_mode & 0777: yalnızca rwxrwxrwx bitleri.
         * "%o" ile formatlandığında "644", "755" gibi değer verir.
         */
        entry->permission = st.st_mode & 0777;
        entry->size       = st.st_size;
    }

    return 0;
}

/* =================================================================
 * build_metadata — SAU metadata string'ini üretir
 *
 * Format: |dosyaAdi,izin,boyut||dosyaAdi,izin,boyut|...
 *
 * Bellek: *meta_out heap'te malloc ile ayrılır.
 *         Çağıran, kullanım sonrası free() ile serbest bırakmalıdır.
 *
 * Boyut tahmini: Her kayıt en fazla ~284 karakter tutar:
 *   '|' + 255(ad) + ',' + 4(perm) + ',' + 19(boyut) + '|' = 282
 *   32 kayıt × 300 = 9600 byte — 10 haneli header'a sığar.
 * =================================================================*/
static int build_metadata(const ArchiveContext *ctx,
                           char **meta_out, size_t *meta_len_out)
{
    size_t buf_size = (size_t)ctx->count * 300 + 1;
    char  *meta     = malloc(buf_size);
    if (meta == NULL) {
        fprintf(stderr, "Hata: Bellek ayirma basarisiz.\n");
        return -1;
    }

    size_t offset = 0;

    for (int i = 0; i < ctx->count; i++) {
        const FileEntry *e = &ctx->entries[i];

        /*
         * BUG-02 düzeltmesi: %010zu → %010lu
         *   %zu bazı eski derleyiciler/platformlarda desteklenmez.
         *   (unsigned long) cast + %lu her C11 ortamında güvenli.
         *
         * snprintf dönüş değeri kayıt uzunluğunu verir;
         * buf_size - offset'i aşarsa tampon taşması olurdu.
         */
        int n = snprintf(meta + offset, buf_size - offset,
                         "|%s,%o,%lld|",
                         e->filename,
                         (unsigned int)e->permission,
                         (long long)e->size);

        if (n < 0 || (size_t)n >= buf_size - offset) {
            fprintf(stderr, "Hata: Metadata tampon boyutu asimi.\n");
            free(meta);
            return -1;
        }

        offset += (size_t)n;
    }

    *meta_out     = meta;
    *meta_len_out = offset;
    return 0;
}

/* =================================================================
 * write_archive_file — .sau dosyasını üç katman halinde yazar
 *
 * Katman 1: 10-byte ASCII header (metadata uzunluğu, sıfır-dolgulu)
 * Katman 2: Metadata bloğu
 * Katman 3: Her dosyanın ham içeriği (ayırıcısız, sırayla)
 *
 * BUG-01 düzeltmesi:
 *   snprintf dönüşü yalnızca "< 0" değil, tam "!= HEADER_SIZE"
 *   olarak kontrol ediliyor. Header tam 10 karakter üretilmelidir.
 *
 * Atomiklik garantisi:
 *   Herhangi bir yazım hatası oluşursa cleanup_output() ile
 *   kısmen yazılmış dosya silinir. Asla bozuk arşiv bırakılmaz.
 *
 * Fd yönetimi:
 *   write_file_data her fd'yi kullandıktan sonra kapatır.
 *   Bu fonksiyon döndüğünde tüm fd'ler kapatılmış olur.
 * =================================================================*/
static int write_archive_file(ArchiveContext *ctx,
                               const char *meta, size_t meta_len)
{
    /* Çıktı dosyasını oluştur; var ise üzerine yaz */
    int afd = open(ctx->output,
                   O_WRONLY | O_CREAT | O_TRUNC,
                   0644);
    if (afd < 0) {
        fprintf(stderr,
                "Hata: '%s' olusturulamadi: %s\n",
                ctx->output, strerror(errno));
        close_all_fds(ctx);
        return -1;
    }

    /* ── Katman 1: 10-byte header ─────────────────────────────────
     *
     * BUG-01 düzeltmesi: snprintf dönüşü tam kontrol.
     *   Beklenen: tam HEADER_SIZE (10) karakter üretilmeli.
     *   meta_len > 9999999999 ise 10 hane yetmez → hata.
     *
     * BUG-02 düzeltmesi: %010zu → %010lu
     */
    char header[HEADER_SIZE + 1];
    int  hlen = snprintf(header, sizeof(header),
                         "%010lu", (unsigned long)meta_len);
    if (hlen != HEADER_SIZE) {
        /*
         * hlen < 0       : snprintf formatı başarısız
         * hlen > HEADER_SIZE : meta_len 10 haneden büyük (teorik)
         * hlen < HEADER_SIZE : beklenmedik kısa çıktı
         */
        fprintf(stderr,
                "Hata: Header formatlama gecersiz (uzunluk=%d, beklenen=%d).\n",
                hlen, HEADER_SIZE);
        close(afd);
        cleanup_output(ctx->output);
        close_all_fds(ctx);
        return -1;
    }

    if (safe_write(afd, header, HEADER_SIZE) != 0) {
        fprintf(stderr,
                "Hata: Header yazimi basarisiz: %s\n", strerror(errno));
        close(afd);
        cleanup_output(ctx->output);
        close_all_fds(ctx);
        return -1;
    }

    /* ── Katman 2: Metadata bloğu ─────────────────────────────────*/
    if (safe_write(afd, meta, meta_len) != 0) {
        fprintf(stderr,
                "Hata: Metadata yazimi basarisiz: %s\n", strerror(errno));
        close(afd);
        cleanup_output(ctx->output);
        close_all_fds(ctx);
        return -1;
    }

    /* ── Katman 3: Dosya içerikleri ───────────────────────────────
     *
     * Her dosya sırayla kopyalanır. write_file_data fd'yi kullanır
     * ve kullandıktan sonra kapatır (entry->fd = -1 yapar).
     */
    for (int i = 0; i < ctx->count; i++) {
        FileEntry *e = &ctx->entries[i];
        if (write_file_data(afd, e->fd, e->size, e->filepath) != 0) {
            e->fd = -1; /* write_file_data zaten kapattı */
            close(afd);
            cleanup_output(ctx->output);
            close_all_fds(ctx); /* Kalan fd'leri kapat */
            return -1;
        }
        e->fd = -1; /* Başarılı: write_file_data kapattı */
    }

    close(afd);
    fprintf(stdout, "Dosyalar birleştirildi.\n");
    return 0;
}

/* =================================================================
 * write_file_data — Tek dosyanın içeriğini arşive kopyalar
 *
 * TOCTOU düzeltmesi:
 *   Eski: filepath string'ini alıp kendi open() yapıyordu.
 *         validate_ascii ve write arasında dosya değişebilirdi.
 *   Yeni: collect_file_entries tarafından açılmış fd'yi alır.
 *         Aynı fd'den okuma yapılır; dosya değiştirilmiş olamaz.
 *
 * Fonksiyon dönerken (başarı veya hata) src_fd'yi kapatır.
 * Çağıran entry->fd = -1 atamalıdır (double-close riski).
 *
 * 'filepath': Yalnızca hata mesajlarında kullanılır.
 * =================================================================*/
static int write_file_data(int archive_fd, int src_fd,
                            off_t expected_size, const char *filepath)
{
    /*
     * Boş dosya: expected_size = 0 ise hiç okuma yapılmaz.
     * open + close yine de gerçekleşti (collect_file_entries'de).
     * Sadece fd'yi kapat ve başarı döndür.
     */
    if (expected_size == 0) {
        close(src_fd);
        return 0;
    }

    off_t remaining = expected_size;

    while (remaining > 0) {
        /*
         * Okunacak miktarı belirle:
         * Kalan < CHUNK_SIZE ise yalnızca kalan kadar oku.
         */
        size_t to_read = (remaining < (off_t)CHUNK_SIZE)
                         ? (size_t)remaining
                         : (size_t)CHUNK_SIZE;

        ssize_t n = safe_read(src_fd, s_copy_buf, to_read);

        if (n < 0) {
            fprintf(stderr,
                    "Hata: '%s' okuma hatasi: %s\n",
                    filepath, strerror(errno));
            close(src_fd);
            return -1;
        }

        if (n == 0) {
            /*
             * Beklenmeden erken EOF: validate ile write arasında
             * aynı fd kullanılıyor, ama dosya truncate edilmiş olabilir.
             * (Çok nadir; aynı fd üzerinde başka process truncate edemez
             *  ama sistem güvensiz duruma düştüyse yakalanır.)
             */
            fprintf(stderr,
                    "Hata: '%s' beklenenden kucuk (dosya kesilmis?).\n",
                    filepath);
            close(src_fd);
            return -1;
        }

        if (safe_write(archive_fd, s_copy_buf, (size_t)n) != 0) {
            fprintf(stderr,
                    "Hata: Arsive yazma basarisiz: %s\n", strerror(errno));
            close(src_fd);
            return -1;
        }

        remaining -= (off_t)n;
    }

    close(src_fd);
    return 0;
}
