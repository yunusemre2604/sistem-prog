# ==============================================================================
# PROJE: tarsau (Sistem Programlama)
# ==============================================================================

# Derleyici ve Temel Bayraklar
CC      = gcc
CFLAGS  = -Wall -Wextra -Werror -pedantic -std=c11 -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
INCDIR  = -Iinclude

# Optimizasyon ve Debug Bayrakları
OPT_RELEASE  = -O2
OPT_DEBUG    = -g3 -O0
OPT_SANITIZE = -g3 -O0 -fsanitize=address,undefined

# Hedef Çalıştırılabilir Dosya
TARGET  = tarsau

# Dizinler
SRCDIR  = src
OBJDIR  = obj

# Kaynak dosyaları
SRCS    = $(SRCDIR)/main.c \
          $(SRCDIR)/archive.c \
          $(SRCDIR)/extract.c \
          $(SRCDIR)/parser.c \
          $(SRCDIR)/utils.c

# Nesne (Object) dosyaları ve Bağımlılık (Dependency) dosyaları
OBJS    = $(SRCS:$(SRCDIR)/%.c=$(OBJDIR)/%.o)
DEPS    = $(OBJS:.o=.d)

# ==============================================================================
# KURALLAR (TARGETS)
# ==============================================================================

.PHONY: all clean fclean re debug sanitize dirs

# 1. Varsayılan Hedef (Release Build)
# -O2 optimizasyonu ile maksimum performans ve taşınabilirlik sağlar.
all: CFLAGS += $(OPT_RELEASE)
all: dirs $(TARGET)

# 2. Debug Hedefi (Valgrind Dostu)
# -g3 ile tam sembol tablosu ve makro debug desteği ekler, -O0 ile optimizasyonu kapatır.
# Valgrind ile memory leak testi yapmak için bu hedef kullanılır.
debug: CFLAGS += $(OPT_DEBUG)
debug: dirs $(TARGET)

# 3. Sanitize Hedefi (ASAN & UBSan)
# AddressSanitizer (Memory Leak/Invalid Access) ve Undefined Behavior Sanitizer kullanır.
# Valgrind kullanılmayacağı zamanlarda en agresif hafıza testi için idealdir.
sanitize: CFLAGS += $(OPT_SANITIZE)
sanitize: dirs $(TARGET)

# Obj dizinini oluşturma
dirs:
	@mkdir -p $(OBJDIR)

# Link (Bağlama) İşlemi
$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^
	@echo "[+] Derleme tamamlandi: $@"

# Compile (Derleme) İşlemi ve Dependency (-MMD -MP)
$(OBJDIR)/%.o: $(SRCDIR)/%.c
	$(CC) $(CFLAGS) $(INCDIR) -MMD -MP -c $< -o $@

# Temizlik İşlemi (Object ve Header bağımlılıkları)
clean:
	@rm -rf $(OBJDIR)
	@echo "[-] Object ve Dependency dosyalari temizlendi."

# Tam Temizlik İşlemi (Çalıştırılabilir dosya dahil)
fclean: clean
	@rm -f $(TARGET)
	@echo "[-] Calistirilabilir dosya ($(TARGET)) temizlendi."

# Yeniden Derleme İşlemi (Temizle ve Yap)
re: fclean all

# Bağımlılık (Dependency) dosyalarını içe aktar
# Eğer header (örn: parser.h) değişirse, make otomatik olarak ilgili .c dosyalarını yeniden derler.
-include $(DEPS)
