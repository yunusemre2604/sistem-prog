/*
 * main.c — tarsau giriş noktası
 *
 * Sorumluluklar:
 *   1. Komut satırı argümanlarını ayrıştır
 *   2. Mod tespiti yap (-b şu an destekleniyor)
 *   3. ArchiveContext'i doldur
 *   4. run_archive() pipeline'ını başlat
 *
 * Bu dosya iş mantığı içermez; tüm doğrulama archive.c'dedir.
 * Extraction kodu ileride -a modu olarak buraya eklenecektir.
 *
 * Desteklenen komut:
 *   tarsau -b dosya1 [dosya2 ...] [-o arsiv.sau]
 */

#include <stdio.h>   /* fprintf         */
#include <stdlib.h>  /* EXIT_*           */
#include <string.h>  /* strcmp, strncpy, memset */

#include "archive.h"
#include "extract.h"

/* ─────────────────────────────────────────────────────────────────
 * print_usage — Kullanım talimatlarını yazdırır
 *
 * 'prog': argv[0] (program adı); hata mesajında gösterilir.
 * Her zaman stderr'e yazar; stdout'a karıştırılmamalıdır.
 * ─────────────────────────────────────────────────────────────────*/
static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Kullanim:\n"
            "  %s -b dosya1 [dosya2 ...] [-o arsiv.sau]\n"
            "  %s -a arsiv.sau [hedef_dizin]\n"
            "\n"
            "Parametreler:\n"
            "  -b          Arsiv olusturma modu\n"
            "  -a          Arsiv acma (extract) modu\n"
            "  -o arsiv    Cikti dosyasi adi (varsayilan: a.sau)\n"
            "\n"
            "Limitler:\n"
            "  Maksimum giris dosyasi : %d\n"
            "  Maksimum toplam boyut  : 200 MB\n"
            "  Yalnizca ASCII metin dosyalari kabul edilir.\n",
            prog, prog, MAX_FILES);
}

/* ─────────────────────────────────────────────────────────────────
 * parse_archive_args — -b modunun argümanlarını ayrıştırır
 *
 * argv[2..(argc-1)] aralığını tarar:
 *   - "-o <isim>" çiftini gördüğünde ctx->output'u günceller.
 *   - Diğer her argümanı giriş dosyası olarak ctx->entries'a ekler.
 *
 * Dönüş: 0 başarı, -1 hata (mesaj stderr'e yazılmış olur).
 *
 * Güvenlik notları:
 *   - strncpy ile MAX_PATH - 1 sınırı uygulanır.
 *   - Null terminator her zaman açıkça set edilir.
 *   - Dosya sayısı MAX_FILES'ı aşarsa erken hata verilir.
 * ─────────────────────────────────────────────────────────────────*/
static int parse_archive_args(int argc, char *argv[], ArchiveContext *ctx)
{
    for (int i = 2; i < argc; i++) {

        if (strcmp(argv[i], "-o") == 0) {
            /* -o bayrağından sonra çıktı dosya adı gelmeli */
            if (i + 1 >= argc) {
                fprintf(stderr,
                        "Hata: -o parametresinden sonra dosya adi "
                        "belirtilmedi.\n");
                return -1;
            }
            strncpy(ctx->output, argv[i + 1], MAX_PATH - 1);
            ctx->output[MAX_PATH - 1] = '\0';
            i++; /* -o değerini bir sonraki iterasyonda tekrar okuma */

        } else {
            /* Giriş dosyası */
            if (ctx->count >= MAX_FILES) {
                fprintf(stderr,
                        "Hata: Maksimum giris dosyasi sayisi %d ile "
                        "sinirlidir.\n",
                        MAX_FILES);
                return -1;
            }
            strncpy(ctx->entries[ctx->count].filepath,
                    argv[i], MAX_PATH - 1);
            ctx->entries[ctx->count].filepath[MAX_PATH - 1] = '\0';
            ctx->count++;
        }
    }

    /* En az bir giriş dosyası zorunludur */
    if (ctx->count == 0) {
        fprintf(stderr,
                "Hata: En az bir giris dosyasi belirtilmesi gerekir.\n");
        return -1;
    }

    return 0;
}

/* ─────────────────────────────────────────────────────────────────
 * main — Program giriş noktası
 *
 * Akış:
 *   1. Argüman sayısı yeterli mi?
 *   2. argv[1] hangi mod?
 *       -b → ArchiveContext hazırla, run_archive() çağır
 *       (diğer modlar ileride buraya eklenir)
 *   3. Dönüş kodunu EXIT_SUCCESS / EXIT_FAILURE'a çevir
 *
 * main() iş mantığı içermez; yalnızca koordinasyon yapar.
 * ─────────────────────────────────────────────────────────────────*/
int main(int argc, char *argv[])
{
    /*
     * En az: tarsau -b dosya1
     * argc minimum: 3
     */
    if (argc < 3) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    /* ── Extract modu: tarsau -a ... ─────────────────────────────*/
    if (strcmp(argv[1], "-a") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Hata: -a parametresinden sonra arsiv dosyasi belirtilmelidir.\n");
            return EXIT_FAILURE;
        }
        if (argc > 4) {
            fprintf(stderr, "Hata: -a modunda en fazla 2 parametre verilebilir.\n");
            return EXIT_FAILURE;
        }

        ExtractContext ctx;
        memset(&ctx, 0, sizeof(ctx));

        strncpy(ctx.archive_file, argv[2], EXTRACT_MAX_PATH - 1);
        ctx.archive_file[EXTRACT_MAX_PATH - 1] = '\0';

        if (argc == 4) {
            strncpy(ctx.target_dir, argv[3], EXTRACT_MAX_PATH - 1);
        } else {
            /* Varsayilan hedef dizin: mevcut dizin */
            strncpy(ctx.target_dir, ".", EXTRACT_MAX_PATH - 1);
        }
        ctx.target_dir[EXTRACT_MAX_PATH - 1] = '\0';

        return (run_extract(&ctx) == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /* ── Archive modu: tarsau -b ... ─────────────────────────────*/
    if (strcmp(argv[1], "-b") == 0) {

        /*
         * ArchiveContext sıfırlanır:
         *   count       = 0
         *   total_size  = 0
         *   entries[][] = {0}
         * Ardından varsayılan çıktı adı set edilir.
         */
        ArchiveContext ctx;
        memset(&ctx, 0, sizeof(ctx));

        /* Varsayılan çıktı: -o verilmezse a.sau kullanılır */
        strncpy(ctx.output, "a.sau", MAX_PATH - 1);
        ctx.output[MAX_PATH - 1] = '\0';

        if (parse_archive_args(argc, argv, &ctx) != 0) {
            return EXIT_FAILURE;
        }

        return (run_archive(&ctx) == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    /* ── Bilinmeyen mod ───────────────────────────────────────────*/
    fprintf(stderr,
            "Hata: Bilinmeyen parametre: '%s'\n\n", argv[1]);
    print_usage(argv[0]);
    return EXIT_FAILURE;
}
