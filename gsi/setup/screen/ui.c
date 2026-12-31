/*
 * darwin-installer's screens (ui.h). Lengths are in points, 390 to the width of a phone, as the letters are distance
 * fields that are sharp at any size. Supports UTF-8 (English, Russian, Ukrainian) via font.h + font_ext.h.
 * Copyright (c) 2026 hacki-oss-distributions.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "ui.h"
#include "font.h"
#include "font_ext.h"
#include "banner.h"

#define BLACK   0x000000u
#define CARD    0x1c1c1eu
#define LINE    0x38383au
#define KEY     0x4a4a4cu
#define KEY2    0x2c2c2eu
#define WHITE   0xffffffu
#define GRAY    0x98989fu
#define BLUE    0x0a84ffu
#define GREEN   0x30d158u
#define RED     0xff453au
#define ORANGE  0xff9f0au

struct at {
	float s, x, w, h;       /* pixels a point; the column's left edge, and its width and the screen's height in points */
};

struct glyph_ref {
	const uint8_t *data;
	uint8_t width, height;
	int8_t left, top;
	uint16_t advance;
};

static struct at
layout(const struct ui *u)
{
	struct at a = { .s = (float)u->w / 390 };

	/* (a tablet, or a phone on its side: a phone's column in the middle) */
	if ((float)u->w * 1.6f > (float)u->h) {
		a.s = fminf((float)u->h / 780, (float)u->w / 390);
	}
	a.w = 390;
	a.x = ((float)u->w - a.w * a.s) / 2;
	a.h = (float)u->h / a.s;
	return a;
}

static inline uint32_t
mix(uint32_t under, uint32_t over, float a)
{
	const uint32_t k = (uint32_t)(a * 256);
	const uint32_t rb = ((under & 0xff00ffu) * (256 - k) + (over & 0xff00ffu) * k) >> 8 & 0xff00ffu;
	const uint32_t g = ((under & 0xff00u) * (256 - k) + (over & 0xff00u) * k) >> 8 & 0xff00u;

	return rb | g;
}

static inline void
dot(struct ui *u, int x, int y, uint32_t rgb, float a)
{
	if (x >= 0 && x < u->w && y >= u->clip0 && y < u->clip1 && a > 0) {
		uint32_t *p = &u->px[(size_t)y * (size_t)u->w + (size_t)x];

		*p = a >= 1 ? rgb : mix(*p, rgb, a);
	}
}

/* a box with round corners, in points of the column */
static void
box(struct ui *u, const struct at *a, float x, float y, float w, float h, float r, uint32_t rgb)
{
	const float x0 = a->x + x * a->s, y0 = y * a->s, x1 = x0 + w * a->s, y1 = y0 + h * a->s;
	const float hw = (x1 - x0) / 2, hh = (y1 - y0) / 2, cx = x0 + hw, cy = y0 + hh;

	r = fminf(r * a->s, fminf(hw, hh));
	for (int py = (int)fmaxf(y0, (float)u->clip0); py <= (int)fminf(y1, (float)u->clip1); py++) {
		for (int px = (int)x0; px <= (int)x1; px++) {
			const float dx = fabsf((float)px + .5f - cx) - hw + r, dy = fabsf((float)py + .5f - cy) - hh + r;
			const float d = hypotf(fmaxf(dx, 0), fmaxf(dy, 0)) + fminf(fmaxf(dx, dy), 0) - r;

			dot(u, px, py, rgb, .5f - d);
		}
	}
}

/* a letter's (or a word's) distance field, its cell (0, 0) at X, Y in pixels, SCALE pixels a cell */
static void
field(struct ui *u, const unsigned char *f, int w, int h, float step, float x, float y, float scale, uint32_t rgb)
{
	if (w <= 0 || h <= 0) {
		return;
	}
	for (int py = (int)fmaxf(floorf(y), (float)u->clip0); py < (int)fminf(ceilf(y + (float)h * scale), (float)u->clip1); py++) {
		for (int px = (int)floorf(x); px < (int)ceilf(x + (float)w * scale); px++) {
			const float cx = ((float)px + .5f - x) / scale - .5f, cy = ((float)py + .5f - y) / scale - .5f;
			const int ix = (int)floorf(cx), iy = (int)floorf(cy);
			const float fx = cx - (float)ix, fy = cy - (float)iy;
			float v = 0;

			for (int k = 0; k < 4; k++) {
				const int gx = ix + (k & 1), gy = iy + (k >> 1);
				const float share = (k & 1 ? fx : 1 - fx) * (k >> 1 ? fy : 1 - fy);

				v += gx < 0 || gy < 0 || gx >= w || gy >= h ? 0 : share * f[gy * w + gx];
			}
			dot(u, px, py, rgb, (v - 128) / step * scale + .5f);
		}
	}
}

/* Decode next UTF-8 codepoint inside S[pos..n); invalid sequences yield '?' advancing 1 byte safely. */
static uint32_t
utf8_next(const char *s, int n, int *pos)
{
	const unsigned char *b = (const unsigned char *)s;
	const int i = *pos;

	if (i >= n) {
		return 0;
	}
	const unsigned char c0 = b[i];
	if (c0 < 0x80u) {
		(*pos)++;
		return c0;
	}
	if ((c0 & 0xe0u) == 0xc0u && i + 1 < n && (b[i + 1] & 0xc0u) == 0x80u) {
		const uint32_t cp = ((uint32_t)(c0 & 0x1fu) << 6) | (uint32_t)(b[i + 1] & 0x3fu);
		if (cp >= 0x80u) {
			*pos = i + 2;
			return cp;
		}
	} else if ((c0 & 0xf0u) == 0xe0u && i + 2 < n && (b[i + 1] & 0xc0u) == 0x80u && (b[i + 2] & 0xc0u) == 0x80u) {
		const uint32_t cp = ((uint32_t)(c0 & 0x0fu) << 12) | ((uint32_t)(b[i + 1] & 0x3fu) << 6) | (uint32_t)(b[i + 2] & 0x3fu);
		if (cp >= 0x800u && (cp < 0xd800u || cp > 0xdfffu)) {
			*pos = i + 3;
			return cp;
		}
	} else if ((c0 & 0xf8u) == 0xf0u && i + 3 < n && (b[i + 1] & 0xc0u) == 0x80u && (b[i + 2] & 0xc0u) == 0x80u &&
	    (b[i + 3] & 0xc0u) == 0x80u) {
		const uint32_t cp = ((uint32_t)(c0 & 0x07u) << 18) | ((uint32_t)(b[i + 1] & 0x3fu) << 12) |
		    ((uint32_t)(b[i + 2] & 0x3fu) << 6) | (uint32_t)(b[i + 3] & 0x3fu);
		if (cp >= 0x10000u && cp <= 0x10ffffu) {
			*pos = i + 4;
			return cp;
		}
	}
	(*pos)++;
	return '?';
}

static struct glyph_ref
glyph_for(uint32_t cp)
{
	if (cp >= ' ' && cp <= '~') {
		const uint32_t idx = cp - ' ';
		return (struct glyph_ref){
			.data = font_data + font_glyphs[idx].at,
			.width = font_glyphs[idx].width,
			.height = font_glyphs[idx].height,
			.left = font_glyphs[idx].left,
			.top = font_glyphs[idx].top,
			.advance = font_glyphs[idx].advance,
		};
	}
	int lo = 0, hi = (int)(sizeof(font_ext_glyphs) / sizeof(font_ext_glyphs[0])) - 1;
	while (lo <= hi) {
		const int mid = lo + (hi - lo) / 2;
		const uint32_t mcp = font_ext_glyphs[mid].codepoint;
		if (mcp == cp) {
			return (struct glyph_ref){
				.data = font_ext_data + font_ext_glyphs[mid].at,
				.width = font_ext_glyphs[mid].width,
				.height = font_ext_glyphs[mid].height,
				.left = font_ext_glyphs[mid].left,
				.top = font_ext_glyphs[mid].top,
				.advance = font_ext_glyphs[mid].advance,
			};
		}
		if (mcp < cp) {
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}
	const uint32_t q = '?' - ' ';
	return (struct glyph_ref){
		.data = font_data + font_glyphs[q].at,
		.width = font_glyphs[q].width,
		.height = font_glyphs[q].height,
		.left = font_glyphs[q].left,
		.top = font_glyphs[q].top,
		.advance = font_glyphs[q].advance,
	};
}

static float
width(const char *s, int n, float size)
{
	float w = 0;
	int pos = 0;

	while (pos < n) {
		const uint32_t cp = utf8_next(s, n, &pos);
		const struct glyph_ref g = glyph_for(cp);

		w += (float)g.advance / 16;
	}
	return w * size / FONT_EM;
}

/* N bytes of UTF-8 text S, a capital's top at Y; in points */
static void
letters(struct ui *u, const struct at *a, const char *s, int n, float x, float y, float size, uint32_t rgb)
{
	const float scale = size * a->s / FONT_EM;
	float pen = a->x + x * a->s;
	int pos = 0;

	while (pos < n) {
		const uint32_t cp = utf8_next(s, n, &pos);
		const struct glyph_ref g = glyph_for(cp);

		field(u, g.data, g.width, g.height, FONT_STEP, pen + g.left * scale, y * a->s + g.top * scale, scale, rgb);
		pen += (float)g.advance / 16 * scale;
	}
}

static void
centered(struct ui *u, const struct at *a, const char *s, float y, float size, uint32_t rgb)
{
	const int n = (int)strlen(s);

	letters(u, a, s, n, (a->w - width(s, n, size)) / 2, y, size, rgb);
}

/* S in lines no wider than the column but MARGIN each side; the first line's top at Y; where the next would be */
static float
lines(struct ui *u, const struct at *a, const char *s, float margin, float y, float size, uint32_t rgb)
{
	const float maxw = a->w - 2 * margin;

	while (*s != 0) {
		const char *eol = strchr(s, '\n');
		const int limit = eol != NULL ? (int)(eol - s) : (int)strlen(s);
		int n = 0, last_space = -1, p = 0;

		while (p < limit) {
			const int prev = p;
			const uint32_t cp = utf8_next(s, limit, &p);

			if (width(s, p, size) > maxw && prev > 0) {
				break;
			}
			if (cp == ' ') {
				last_space = prev;
			}
			n = p;
		}
		if (n < limit && last_space > 0) {
			n = last_space;
		}
		const int next = n < limit && s[n] == ' ' ? n + 1 : n + (n == limit && eol != NULL);
		const float w = width(s, n, size);

		letters(u, a, s, n, (a->w - w) / 2, y, size, rgb);
		y += size * 1.4f;
		s += next;
	}
	return y;
}

static void
spot(struct ui *u, const struct at *a, float x, float y, float w, float h, int what)
{
	if (u->nspots < (int)(sizeof(u->spots) / sizeof(u->spots[0])) && what != UI_NONE) {
		u->spots[u->nspots].x0 = (short)fmaxf(a->x + x * a->s, 0);
		u->spots[u->nspots].y0 = (short)fmaxf(y * a->s, 0);
		u->spots[u->nspots].x1 = (short)fminf(a->x + (x + w) * a->s, (float)u->w);
		u->spots[u->nspots].y1 = (short)fminf((y + h) * a->s, (float)u->h);
		u->spots[u->nspots].what = what;
		u->nspots++;
	}
}

static void
button(struct ui *u, const struct at *a, const char *s, float y, int what, uint32_t back, uint32_t ink)
{
	const float x = 32, w = a->w - 64, h = 50;

	box(u, a, x, y, w, h, 14, u->held == what ? mix(back, WHITE, .25f) : back);
	centered(u, a, s, y + 18, 17, ink);
	spot(u, a, x, y, w, h, what);
}

static void
link_to(struct ui *u, const struct at *a, const char *s, float x, float y, int right, int what)
{
	const float w = width(s, (int)strlen(s), 17);

	x -= right ? w : 0;
	letters(u, a, s, (int)strlen(s), x, y, 17, u->held == what ? mix(BLUE, WHITE, .4f) : BLUE);
	spot(u, a, x - 16, y - 18, w + 32, 48, what);
}

static void
word(struct ui *u, const struct at *a, float y, float height)
{
	const float scale = height * a->s / BANNER_HEIGHT;

	field(u, banner, BANNER_WIDTH, BANNER_HEIGHT, BANNER_STEP, ((float)u->w - BANNER_WIDTH * scale) / 2, y * a->s, scale, WHITE);
}

/* ---- localized strings ----------------------------------------------------------------------------------------- */

enum {
	S_LANG_TITLE, S_CONTINUE, S_BACK, S_WELCOME_TITLE, S_WIFI_BTN, S_LOCAL_BTN, S_RESUME_BTN, S_INFO_VER,
	S_INFO_SRC, S_SRC_WIFI, S_SRC_LOCAL, S_INFO_FREE, S_FREE, S_NEED, S_PHONE, S_POWER, S_CHARGE, S_WIFI_TITLE,
	S_WIFI_SUB, S_WIFI_SEARCHING, S_WIFI_RESCAN, S_PASS_TITLE, S_PASS_OF, S_PASS_HIDE, S_PASS_SHOW, S_PASS_DEL,
	S_PASS_SPACE, S_PASS_JOIN, S_STEP_DL, S_STEP_UNPACK, S_STEP_PREP, S_STEP_CHECK, S_WORK_NOTICE, S_STOP, S_TRY_AGAIN,
	S_CHOOSE_WIFI, S_P_MODEL, S_P_CHIP, S_P_GPU, S_P_MEMORY, S_P_SCREEN, S_P_BATTERY, S_P_LINUX,
	S_P_NOTE, S_RESTART, S_RESTART_SUB, S_OFF, S_OFF_SUB, S_ERASE, S_ERASE_SUB, S_ERASE_TITLE, S_ERASE_TEXT,
	S_ERASE_DO, S_CANCEL,
	S_COUNT
};

static const char *const strings[UI_LANG_COUNT][S_COUNT] = {
	[UI_LANG_EN] = {
		[S_LANG_TITLE] = "Language",
		[S_CONTINUE] = "Continue",
		[S_BACK] = "Back",
		[S_WELCOME_TITLE] = "Install iOS",
		[S_WIFI_BTN] = "Choose a Wi-Fi Network",
		[S_LOCAL_BTN] = "Start Installation",
		[S_RESUME_BTN] = "Continue Installation",
		[S_INFO_VER] = "System",
		[S_INFO_SRC] = "Download",
		[S_SRC_WIFI] = "%.1f GB over Wi-Fi",
		[S_SRC_LOCAL] = "Already on the phone",
		[S_INFO_FREE] = "Storage",
		[S_FREE] = "%.0f GB free of %.0f needed",
		[S_NEED] = "%.0f GB needed",
		[S_PHONE] = "This Phone",
		[S_POWER] = "Power and Reset",
		[S_CHARGE] = "The battery is at %d%%. Connect the charger first.",
		[S_WIFI_TITLE] = "Choose a Wi-Fi Network",
		[S_WIFI_SUB] = "iOS is downloaded from Apple over it.",
		[S_WIFI_SEARCHING] = "Searching…",
		[S_WIFI_RESCAN] = "Rescan",
		[S_PASS_TITLE] = "Enter the Password",
		[S_PASS_OF] = "for “%.*s”",
		[S_PASS_HIDE] = "Hide",
		[S_PASS_SHOW] = "Show",
		[S_PASS_DEL] = "Del",
		[S_PASS_SPACE] = "space",
		[S_PASS_JOIN] = "Join",
		[S_STEP_DL] = "Download",
		[S_STEP_UNPACK] = "Unpacking",
		[S_STEP_PREP] = "Preparation",
		[S_STEP_CHECK] = "Check",
		[S_WORK_NOTICE] = "Keep the phone on its charger. What is done stays: it goes on from here after a restart.",
		[S_STOP] = "Pause",
		[S_TRY_AGAIN] = "Try Again",
		[S_CHOOSE_WIFI] = "Another Wi-Fi Network",
		[S_P_MODEL] = "Model",
		[S_P_CHIP] = "Chip",
		[S_P_GPU] = "Graphics",
		[S_P_MEMORY] = "Memory",
		[S_P_SCREEN] = "Screen",
		[S_P_BATTERY] = "Battery",
		[S_P_LINUX] = "Linux",
		[S_P_NOTE] = "Read from the phone itself. Nothing of this is sent anywhere.",
		[S_RESTART] = "Restart",
		[S_RESTART_SUB] = "Started with DSU: to the phone's own system",
		[S_OFF] = "Turn Off",
		[S_OFF_SUB] = "What is downloaded stays",
		[S_ERASE] = "Start Over",
		[S_ERASE_SUB] = "Delete the %.1f GB of this installation",
		[S_ERASE_TITLE] = "Delete What Is Downloaded?",
		[S_ERASE_TEXT] = "%.1f GB of the unfinished installation are deleted and downloaded again. Nothing else on the phone is touched.",
		[S_ERASE_DO] = "Delete and Start Over",
		[S_CANCEL] = "Cancel",
	},
	[UI_LANG_RU] = {
		[S_LANG_TITLE] = "Язык",
		[S_CONTINUE] = "Продолжить",
		[S_BACK] = "Назад",
		[S_WELCOME_TITLE] = "Установка iOS",
		[S_WIFI_BTN] = "Выбрать сеть Wi-Fi",
		[S_LOCAL_BTN] = "Начать установку",
		[S_RESUME_BTN] = "Продолжить установку",
		[S_INFO_VER] = "Система",
		[S_INFO_SRC] = "Загрузка",
		[S_SRC_WIFI] = "%.1f ГБ по Wi-Fi",
		[S_SRC_LOCAL] = "Уже на телефоне",
		[S_INFO_FREE] = "Память",
		[S_FREE] = "%.0f ГБ, нужно %.0f",
		[S_NEED] = "нужно %.0f ГБ",
		[S_PHONE] = "Об устройстве",
		[S_POWER] = "Питание и сброс",
		[S_CHARGE] = "Батарея: %d%%. Сначала подключите зарядку.",
		[S_WIFI_TITLE] = "Выберите сеть Wi-Fi",
		[S_WIFI_SUB] = "Через неё iOS загружается с серверов Apple.",
		[S_WIFI_SEARCHING] = "Поиск сетей…",
		[S_WIFI_RESCAN] = "Обновить",
		[S_PASS_TITLE] = "Введите пароль",
		[S_PASS_OF] = "для сети «%.*s»",
		[S_PASS_HIDE] = "Скрыть",
		[S_PASS_SHOW] = "Показать",
		[S_PASS_DEL] = "Стереть",
		[S_PASS_SPACE] = "пробел",
		[S_PASS_JOIN] = "Войти",
		[S_STEP_DL] = "Загрузка",
		[S_STEP_UNPACK] = "Распаковка",
		[S_STEP_PREP] = "Подготовка",
		[S_STEP_CHECK] = "Проверка",
		[S_WORK_NOTICE] = "Не отключайте зарядку. Сделанное сохраняется: после перезапуска установка продолжится отсюда.",
		[S_STOP] = "Пауза",
		[S_TRY_AGAIN] = "Повторить",
		[S_CHOOSE_WIFI] = "Другая сеть Wi-Fi",
		[S_P_MODEL] = "Модель",
		[S_P_CHIP] = "Процессор",
		[S_P_GPU] = "Графика",
		[S_P_MEMORY] = "Оперативная",
		[S_P_SCREEN] = "Экран",
		[S_P_BATTERY] = "Батарея",
		[S_P_LINUX] = "Linux",
		[S_P_NOTE] = "Всё это прочитано с самого телефона и никуда не отправляется.",
		[S_RESTART] = "Перезагрузить",
		[S_RESTART_SUB] = "Запуск через DSU: в систему телефона",
		[S_OFF] = "Выключить",
		[S_OFF_SUB] = "Загруженное сохранится",
		[S_ERASE] = "Начать заново",
		[S_ERASE_SUB] = "Удалить %.1f ГБ этой установки",
		[S_ERASE_TITLE] = "Удалить загруженное?",
		[S_ERASE_TEXT] = "Будут удалены %.1f ГБ незаконченной установки, их придётся загрузить снова. Остальное на телефоне не изменится.",
		[S_ERASE_DO] = "Удалить и начать заново",
		[S_CANCEL] = "Отмена",
	},
	[UI_LANG_UK] = {
		[S_LANG_TITLE] = "Мова",
		[S_CONTINUE] = "Продовжити",
		[S_BACK] = "Назад",
		[S_WELCOME_TITLE] = "Встановлення iOS",
		[S_WIFI_BTN] = "Обрати мережу Wi-Fi",
		[S_LOCAL_BTN] = "Почати встановлення",
		[S_RESUME_BTN] = "Продовжити встановлення",
		[S_INFO_VER] = "Система",
		[S_INFO_SRC] = "Завантаження",
		[S_SRC_WIFI] = "%.1f ГБ через Wi-Fi",
		[S_SRC_LOCAL] = "Уже на телефоні",
		[S_INFO_FREE] = "Пам'ять",
		[S_FREE] = "%.0f ГБ, треба %.0f",
		[S_NEED] = "треба %.0f ГБ",
		[S_PHONE] = "Про пристрій",
		[S_POWER] = "Живлення та скидання",
		[S_CHARGE] = "Батарея: %d%%. Спочатку під'єднайте зарядку.",
		[S_WIFI_TITLE] = "Оберіть мережу Wi-Fi",
		[S_WIFI_SUB] = "Через неї iOS завантажується з серверів Apple.",
		[S_WIFI_SEARCHING] = "Пошук мереж…",
		[S_WIFI_RESCAN] = "Оновити",
		[S_PASS_TITLE] = "Введіть пароль",
		[S_PASS_OF] = "для мережі «%.*s»",
		[S_PASS_HIDE] = "Сховати",
		[S_PASS_SHOW] = "Показати",
		[S_PASS_DEL] = "Стерти",
		[S_PASS_SPACE] = "пробіл",
		[S_PASS_JOIN] = "Увійти",
		[S_STEP_DL] = "Завантаження",
		[S_STEP_UNPACK] = "Розпакування",
		[S_STEP_PREP] = "Підготовка",
		[S_STEP_CHECK] = "Перевірка",
		[S_WORK_NOTICE] = "Не від'єднуйте зарядку. Зроблене зберігається: після перезапуску встановлення продовжиться звідси.",
		[S_STOP] = "Пауза",
		[S_TRY_AGAIN] = "Спробувати знову",
		[S_CHOOSE_WIFI] = "Інша мережа Wi-Fi",
		[S_P_MODEL] = "Модель",
		[S_P_CHIP] = "Процесор",
		[S_P_GPU] = "Графіка",
		[S_P_MEMORY] = "Оперативна",
		[S_P_SCREEN] = "Екран",
		[S_P_BATTERY] = "Батарея",
		[S_P_LINUX] = "Linux",
		[S_P_NOTE] = "Усе це прочитано з самого телефону й нікуди не надсилається.",
		[S_RESTART] = "Перезавантажити",
		[S_RESTART_SUB] = "Запуск через DSU: у систему телефону",
		[S_OFF] = "Вимкнути",
		[S_OFF_SUB] = "Завантажене збережеться",
		[S_ERASE] = "Почати заново",
		[S_ERASE_SUB] = "Видалити %.1f ГБ цього встановлення",
		[S_ERASE_TITLE] = "Видалити завантажене?",
		[S_ERASE_TEXT] = "Буде видалено %.1f ГБ незавершеного встановлення, їх доведеться завантажити знову. Решта на телефоні не зміниться.",
		[S_ERASE_DO] = "Видалити й почати заново",
		[S_CANCEL] = "Скасувати",
	},
};

static const char *const languages[UI_LANG_COUNT] = { "English", "Русский", "Українська" };

static const char *
tr(const struct ui *u, int id)
{
	const int l = u->lang < UI_LANG_COUNT ? u->lang : UI_LANG_EN;

	return strings[l][id];
}

/* the arcs of a network's strength: 0 to 3 of them lit, over a dot */
static void
strength(struct ui *u, const struct at *a, float x, float y, int lit)
{
	const float cx = a->x + x * a->s, cy = (y + 7) * a->s, unit = a->s;

	for (int py = (int)(cy - 17 * unit); py <= (int)(cy + 2 * unit); py++) {
		for (int px = (int)(cx - 14 * unit); px <= (int)(cx + 14 * unit); px++) {
			const float dx = (float)px + .5f - cx, dy = cy - (float)py - .5f, d = hypotf(dx, dy) / unit;

			if (dy < fabsf(dx) * .95f - 2 * unit) {
				continue;
			}
			for (int i = 0; i < 4; i++) {
				const float edge = i == 0 ? d - 2.2f : fabsf(d - (float)i * 4.4f - .8f) - 1.2f;

				dot(u, px, py, i <= lit ? WHITE : 0x55555au, .5f - edge * unit);
			}
		}
	}
}

static void
lock(struct ui *u, const struct at *a, float x, float y)
{
	box(u, a, x - 4, y - 7.5f, 8, 12, 4, GRAY);
	box(u, a, x - 2.4f, y - 5.9f, 4.8f, 10, 2.4f, CARD);
	box(u, a, x - 5.5f, y - 1.5f, 11, 8.5f, 2, GRAY);
}

#define ROW     50.0f
#define SIDE    20.0f           /* from the column's edge to a card */
#define LEAST   693.0f          /* the height of the lowest column drawn for: 540 by 960 */

/* S no wider than MOST, its end dropped and dots put there; at most SIZE - 1 bytes of it. Its width. */
static float
fitted(char *to, size_t size, const char *s, float most, float points)
{
	int n = (int)strlen(s);

	snprintf(to, size, "%s", s);
	if ((size_t)n < size && width(to, n, points) <= most) {
		return width(to, n, points);
	}
	n = n < (int)size - 4 ? n : (int)size - 4;
	while (n > 0) {
		n--;
		while (n > 0 && ((unsigned char)s[n] & 0xc0u) == 0x80u) {
			n--;                            /* (never in the middle of a letter) */
		}
		snprintf(to, size, "%.*s…", n, s);
		if (width(to, (int)strlen(to), points) <= most) {
			break;
		}
	}
	return width(to, (int)strlen(to), points);
}

/* the arrow of a row that opens something (RIGHT), or of the way back */
static void
arrow(struct ui *u, const struct at *a, float x, float y, int right, uint32_t rgb)
{
	const float unit = a->s, cx = a->x + x * unit, cy = y * unit, reach = 5.5f;

	for (int py = (int)(cy - 8 * unit); py <= (int)(cy + 8 * unit); py++) {
		for (int px = (int)(cx - 8 * unit); px <= (int)(cx + 8 * unit); px++) {
			const float dx = ((float)px + .5f - cx) / unit * (right ? 1 : -1), dy = fabsf((float)py + .5f - cy) / unit;
			/* (how far along the stroke from its tip, no further than it is long, and how far off it) */
			const float along = fminf(fmaxf((dy - dx + 2.5f) / 2, 0), reach);
			const float d = hypotf(dx - 2.5f + along, dy - along) - 1.05f;

			dot(u, px, py, rgb, .5f - d * unit);
		}
	}
}

static void
card(struct ui *u, const struct at *a, float y, float height)
{
	box(u, a, SIDE, y, a->w - 2 * SIDE, height, 14, CARD);
}

/*
 * Row I of the N of a card that begins at TOP: LABEL, VALUE at the right and, where WHAT is something to touch, the arrow that
 * says so.
 */
static void
row(struct ui *u, const struct at *a, float top, int i, int n, const char *label, const char *value, uint32_t ink, int what)
{
	const float y = top + (float)i * ROW, end = a->w - SIDE - (what != UI_NONE ? 34 : 16);
	const float said = width(label, (int)strlen(label), 16);
	char s[128];

	if (what != UI_NONE && u->held == what) {
		box(u, a, SIDE, y, a->w - 2 * SIDE, ROW, 14, LINE);
	}
	letters(u, a, label, (int)strlen(label), SIDE + 16, y + ROW / 2 - 6, 16, WHITE);
	if (value[0] != 0) {
		const float w = fitted(s, sizeof(s), value, end - (SIDE + 16) - said - 14, 15);

		letters(u, a, s, (int)strlen(s), end - w, y + ROW / 2 - 5.5f, 15, ink);
	}
	if (what != UI_NONE) {
		arrow(u, a, a->w - SIDE - 18, y + ROW / 2, 1, 0x6a6a6eu);
		spot(u, a, SIDE, y, a->w - 2 * SIDE, ROW, what);
	}
	if (i + 1 < n) {
		box(u, a, SIDE + 16, y + ROW - .5f, a->w - 2 * SIDE - 16, .7f, 0, LINE);
	}
}

/* the way back, and a screen's name under it */
static void
header(struct ui *u, const struct at *a, float top, const char *title)
{
	arrow(u, a, 26, top + 12, 0, u->held == UI_BACK ? mix(BLUE, WHITE, .4f) : BLUE);
	link_to(u, a, tr(u, S_BACK), 38, top + 6, 0, UI_BACK);
	centered(u, a, title, top + 50, 25, WHITE);
}

static void
language_screen(struct ui *u, const struct at *a, float top)
{
	const float y0 = top + 104;

	header(u, a, top, tr(u, S_LANG_TITLE));
	card(u, a, y0, ROW * UI_LANG_COUNT);
	for (int i = 0; i < UI_LANG_COUNT; i++) {
		const float y = y0 + (float)i * ROW;

		if (u->held == UI_LANG_OPT + i) {
			box(u, a, SIDE, y, a->w - 2 * SIDE, ROW, 14, LINE);
		}
		letters(u, a, languages[i], (int)strlen(languages[i]), SIDE + 16, y + ROW / 2 - 6, 17, WHITE);
		if (u->lang == i) {
			letters(u, a, "✓", 3, a->w - SIDE - 34, y + ROW / 2 - 6, 17, BLUE);
		}
		if (i + 1 < UI_LANG_COUNT) {
			box(u, a, SIDE + 16, y + ROW - .5f, a->w - 2 * SIDE - 16, .7f, 0, LINE);
		}
		spot(u, a, SIDE, y, a->w - 2 * SIDE, ROW, UI_LANG_OPT + i);
	}
	button(u, a, tr(u, S_CONTINUE), a->h - 96, UI_NEXT, BLUE, WHITE);
}

static void
welcome_screen(struct ui *u, const struct at *a)
{
	const float y = a->h * .07f + (a->h - LEAST) * .05f, facts = y + 112, menu = facts + 3 * ROW + 16;
	const int lacks = u->free_gb > .05 && u->free_gb < u->room;
	char s[128];

	word(u, a, y, 46);
	centered(u, a, tr(u, S_WELCOME_TITLE), y + 68, 24, WHITE);

	card(u, a, facts, 3 * ROW);
	row(u, a, facts, 0, 3, tr(u, S_INFO_VER), u->name[0] ? u->name : "iOS", GRAY, UI_NONE);
	snprintf(s, sizeof(s), tr(u, S_SRC_WIFI), u->load);
	row(u, a, facts, 1, 3, tr(u, S_INFO_SRC), u->ipsw_ready ? tr(u, S_SRC_LOCAL) : s, u->ipsw_ready ? GREEN : GRAY, UI_NONE);
	if (u->free_gb > .05) {
		snprintf(s, sizeof(s), tr(u, S_FREE), floor(u->free_gb), ceil(u->room));
	} else {
		snprintf(s, sizeof(s), tr(u, S_NEED), ceil(u->room));
	}
	row(u, a, facts, 2, 3, tr(u, S_INFO_FREE), s, lacks ? RED : GRAY, UI_NONE);

	card(u, a, menu, 3 * ROW);
	row(u, a, menu, 0, 3, tr(u, S_PHONE), u->phone[UI_PHONE_MODEL].value, GRAY, UI_PHONE_PICK);
	row(u, a, menu, 1, 3, tr(u, S_LANG_TITLE), languages[u->lang < UI_LANG_COUNT ? u->lang : UI_LANG_EN], GRAY, UI_LANG_PICK);
	row(u, a, menu, 2, 3, tr(u, S_POWER), "", GRAY, UI_POWER_PICK);
	if (u->battery >= 0 && u->battery < 30 && !u->charging) {
		snprintf(s, sizeof(s), tr(u, S_CHARGE), u->battery);
		lines(u, a, s, 32, menu + 3 * ROW + 16, 14, ORANGE);
	}
	button(u, a, tr(u, u->had_gb > .05 ? S_RESUME_BTN : u->ipsw_ready ? S_LOCAL_BTN : S_WIFI_BTN), a->h - 96, UI_NEXT, BLUE, WHITE);
}

/* what the phone is, as far as it says so itself */
static void
phone_screen(struct ui *u, const struct at *a, float top)
{
	static const int labels[UI_PHONE_COUNT] = { S_P_MODEL, S_P_CHIP, S_P_GPU, S_P_MEMORY, S_P_SCREEN, S_P_BATTERY, S_P_LINUX };
	int n = 0, i = 0;

	for (int k = 0; k < UI_PHONE_COUNT; k++) {
		n += u->phone[k].value[0] != 0;
	}
	header(u, a, top, tr(u, S_PHONE));
	if (n > 0) {
		card(u, a, top + 104, (float)n * ROW);
	}
	for (int k = 0; k < UI_PHONE_COUNT; k++) {
		const int state = u->phone[k].state;

		if (u->phone[k].value[0] != 0) {
			row(u, a, top + 104, i++, n, tr(u, labels[k]), u->phone[k].value, state == UI_GOOD ? GREEN : state == UI_POOR ? ORANGE : GRAY, UI_NONE);
		}
	}
	lines(u, a, tr(u, S_P_NOTE), 36, top + 122 + (float)n * ROW, 14, GRAY);
}

#define TALL    66.0f

/* a row with a second line under its name */
static void
tall(struct ui *u, const struct at *a, float top, int i, int n, const char *label, const char *under, uint32_t ink, int what)
{
	const float y = top + (float)i * TALL;

	if (u->held == what) {
		box(u, a, SIDE, y, a->w - 2 * SIDE, TALL, 14, LINE);
	}
	letters(u, a, label, (int)strlen(label), SIDE + 16, y + 17, 17, ink);
	letters(u, a, under, (int)strlen(under), SIDE + 16, y + 40, 13, GRAY);
	arrow(u, a, a->w - SIDE - 18, y + TALL / 2, 1, 0x6a6a6eu);
	spot(u, a, SIDE, y, a->w - 2 * SIDE, TALL, what);
	if (i + 1 < n) {
		box(u, a, SIDE + 16, y + TALL - .5f, a->w - 2 * SIDE - 16, .7f, 0, LINE);
	}
}

static void
power_screen(struct ui *u, const struct at *a, float top)
{
	const int n = u->had_gb > .05 ? 3 : 2;
	char s[128];

	header(u, a, top, tr(u, S_POWER));
	card(u, a, top + 104, TALL * (float)n);
	tall(u, a, top + 104, 0, n, tr(u, S_RESTART), tr(u, S_RESTART_SUB), WHITE, UI_RESTART);
	tall(u, a, top + 104, 1, n, tr(u, S_OFF), tr(u, S_OFF_SUB), WHITE, UI_OFF);
	if (n == 3) {
		snprintf(s, sizeof(s), tr(u, S_ERASE_SUB), u->had_gb);
		tall(u, a, top + 104, 2, n, tr(u, S_ERASE), s, RED, UI_ERASE_PICK);
	}
}

static void
erase_screen(struct ui *u, const struct at *a, float top)
{
	char s[384];

	header(u, a, top, tr(u, S_ERASE_TITLE));
	snprintf(s, sizeof(s), tr(u, S_ERASE_TEXT), u->had_gb);
	lines(u, a, s, 36, top + 100, 16, GRAY);
	button(u, a, tr(u, S_ERASE_DO), a->h - 158, UI_ERASE_DO, RED, WHITE);
	button(u, a, tr(u, S_CANCEL), a->h - 96, UI_BACK, KEY2, WHITE);
}

/* where the list of networks is, in points; how far it can be moved up */
static float
list_top(const struct at *a)
{
	return a->h * .07f + 118;
}

static float
list_most(const struct ui *u, const struct at *a)
{
	return fmaxf((float)u->count * ROW - (a->h - 16 - list_top(a)), 0);
}

int
ui_drag(struct ui *u, float from, int pixels)
{
	const struct at a = layout(u);
	const float to = fminf(fmaxf(from - (float)pixels / a.s, 0), list_most(u, &a));
	const int moved = fabsf(to - u->scroll) * a.s >= 1;

	if (moved) {
		u->scroll = to;
	}
	return moved;
}

static void
networks(struct ui *u, const struct at *a, float top)
{
	const float list = list_top(a), bottom = a->h - 16, most = list_most(u, a);

	header(u, a, top, tr(u, S_WIFI_TITLE));
	link_to(u, a, tr(u, S_WIFI_RESCAN), a->w - 24, top + 6, 1, UI_SCAN);
	lines(u, a, tr(u, S_WIFI_SUB), 24, top + 86, 14, GRAY);
	if (u->count == 0) {
		centered(u, a, tr(u, S_WIFI_SEARCHING), list + 60, 17, GRAY);
		return;
	}
	u->scroll = fminf(fmaxf(u->scroll, 0), most);
	u->clip0 = (int)(list * a->s);
	u->clip1 = (int)(bottom * a->s) < u->h ? (int)(bottom * a->s) : u->h;
	card(u, a, list - u->scroll, ROW * (float)u->count);
	for (int i = 0; i < u->count; i++) {
		const struct ui_network *n = &u->networks[i];
		const float y = list - u->scroll + (float)i * ROW, from = fmaxf(y, list), to = fminf(y + ROW, bottom);
		const int what = UI_NETWORK + i;
		char name[33], s[64];

		if (to <= from) {
			continue;
		}
		memcpy(name, n->ssid, sizeof(n->ssid));
		name[n->ssid_length <= 32 ? n->ssid_length : 32] = 0;
		(void)fitted(s, sizeof(s), name, a->w - 2 * SIDE - 100, 17);
		if (u->held == what) {
			box(u, a, SIDE, y, a->w - 2 * SIDE, ROW, 14, LINE);
		}
		letters(u, a, s, (int)strlen(s), SIDE + 16, y + ROW / 2 - 6, 17, WHITE);
		if (n->secure) {
			lock(u, a, a->w - SIDE - 56, y + ROW / 2);
		}
		strength(u, a, a->w - SIDE - 26, y + ROW / 2, n->rssi > -60 ? 3 : n->rssi > -72 ? 2 : 1);
		if (i + 1 < u->count) {
			box(u, a, SIDE + 16, y + ROW - .5f, a->w - 2 * SIDE - 16, .7f, 0, LINE);
		}
		/* (a sliver at the list's end is not to be hit by accident) */
		if (to - from > 14) {
			spot(u, a, SIDE, from, a->w - 2 * SIDE, to - from, what);
		}
	}
	if (most > 0) {
		const float all = (float)u->count * ROW, seen = bottom - list, length = fmaxf(seen * seen / all, 24);

		box(u, a, a->w - 12, list + (seen - length) * u->scroll / most, 3, length, 1.5f, 0x5a5a5eu);
	}
	u->clip0 = 0;
	u->clip1 = u->h;
}

static void
key(struct ui *u, const struct at *a, const char *s, float x, float y, float w, int what, uint32_t back)
{
	const int n = (int)strlen(s);
	float size = n == 1 ? 22 : 15;

	while (size > 11 && width(s, n, size) > w - 8) {
		size -= 1;
	}
	box(u, a, x, y, w, 42, 6, u->held == what ? mix(back, WHITE, .35f) : back);
	letters(u, a, s, n, x + (w - width(s, n, size)) / 2, y + 21 - size * .36f, size, WHITE);
	spot(u, a, x - 3, y - 6, w + 6, 54, what);
}

static void
password(struct ui *u, const struct at *a, float top)
{
	static const char *const rows[3][3] = {
		{ "qwertyuiop", "asdfghjkl", "zxcvbnm" },
		{ "1234567890", "-/:;()$&@\"", ".,?!'" },
		{ "[]{}#%^*+=", "_\\|~<>`", ".,?!'" },
	};
	const struct ui_network *n = &u->networks[u->chosen];
	const int length = (int)strlen(u->password), ready = length >= 8;
	const float bottom = a->h - 40, one = 33;
	char s[96];
	float x, y = bottom - 4 * 54;

	header(u, a, top, tr(u, S_PASS_TITLE));
	snprintf(s, sizeof(s), tr(u, S_PASS_OF), n->ssid_length, (const char *)n->ssid);
	{
		char name[96];

		(void)fitted(name, sizeof(name), s, a->w - 48, 15);
		centered(u, a, name, top + 88, 15, GRAY);
	}
	box(u, a, 16, top + 124, a->w - 32, 50, 12, CARD);
	for (int i = 0; i <= length; i++) {
		s[i] = i < length && !u->show ? '*' : u->password[i];
	}
	const char *from = s;
	while (width(from, (int)strlen(from), 18) > a->w - 140) {
		from++;
	}
	letters(u, a, from, (int)strlen(from), 32, top + 142, 18, WHITE);
	box(u, a, 33 + width(from, (int)strlen(from), 18), top + 137, 1.6f, 24, 0, BLUE);
	link_to(u, a, tr(u, u->show ? S_PASS_HIDE : S_PASS_SHOW), a->w - 32, top + 143, 1, UI_SHOW);
	lines(u, a, u->text, 32, top + 190, 15, RED);

	box(u, a, -a->x / a->s, y - 12, (float)u->w / a->s, a->h - y + 12, 0, 0x161618u);
	for (int r = 0; r < 3; r++, y += 54) {
		const char *row = rows[u->symbols][r];
		const int count = (int)strlen(row);
		const float w = r == 2 && u->symbols ? 46 : one;

		x = (a->w - (float)count * (w + 6) + 6) / 2;
		for (int i = 0; i < count; i++, x += w + 6) {
			const char c = u->shift && !u->symbols && row[i] >= 'a' && row[i] <= 'z' ? (char)(row[i] - 32) : row[i];

			key(u, a, (char[]){ c, 0 }, x, y, w, UI_KEY + c, KEY);
		}
		if (r == 2) {
			key(u, a, u->symbols == 0 ? "Aa" : u->symbols == 1 ? "#+=" : "123", 3, y, 44, UI_SHIFT,
			    u->shift && !u->symbols ? BLUE : KEY2);
			key(u, a, tr(u, S_PASS_DEL), a->w - 57, y, 54, UI_DELETE, KEY2);
		}
	}
	key(u, a, u->symbols ? "ABC" : "123", 3, y, 82, UI_SYMBOLS, KEY2);
	key(u, a, tr(u, S_PASS_SPACE), 91, y, a->w - 91 * 2, UI_KEY + ' ', KEY);
	key(u, a, tr(u, S_PASS_JOIN), a->w - 85, y, 82, ready ? UI_JOIN : UI_NONE, ready ? BLUE : KEY2);
}

/* how far the installation is: the whole in percent, and which of its three steps are behind it */
static void
work_screen(struct ui *u, const struct at *a)
{
	const int steps[] = { u->ipsw_ready ? S_STEP_UNPACK : S_STEP_DL, S_STEP_PREP, S_STEP_CHECK };
	const float y = a->h * .09f, list = y + 262;
	char s[32];

	word(u, a, y, 44);
	snprintf(s, sizeof(s), "%d%%", (int)(u->done * 100));
	centered(u, a, s, y + 84, 52, WHITE);
	box(u, a, 44, y + 152, a->w - 88, 8, 4, LINE);
	if (u->done > 0) {
		box(u, a, 44, y + 152, fmaxf((a->w - 88) * (float)fmin(u->done, 1), 8), 8, 4, BLUE);
	}
	centered(u, a, u->title, y + 180, 18, WHITE);
	if (u->text[0] != 0) {
		lines(u, a, u->text, 32, y + 208, 15, GRAY);
	}
	if (u->detail[0] != 0) {
		centered(u, a, u->detail, y + 232, 14, BLUE);
	}
	card(u, a, list, 3 * ROW);
	for (int i = 0; i < 3; i++) {
		const float line = list + (float)i * ROW;

		letters(u, a, tr(u, steps[i]), (int)strlen(tr(u, steps[i])), SIDE + 52, line + ROW / 2 - 6, 16, i <= u->step ? WHITE : GRAY);
		if (i < u->step) {
			letters(u, a, "✓", 3, SIDE + 18, line + ROW / 2 - 6, 17, GREEN);
		} else {
			box(u, a, SIDE + 20, line + ROW / 2 - 5, 10, 10, 5, i == u->step ? BLUE : 0x5a5a5eu);
		}
		if (i < 2) {
			box(u, a, SIDE + 52, line + ROW - .5f, a->w - 2 * SIDE - 52, .7f, 0, LINE);
		}
	}
	lines(u, a, tr(u, S_WORK_NOTICE), 32, list + 3 * ROW + 16, 13, GRAY);
	link_to(u, a, tr(u, S_STOP), (a->w + width(tr(u, S_STOP), (int)strlen(tr(u, S_STOP)), 17)) / 2, a->h - 54, 1, UI_STOP);
}

static void
error_screen(struct ui *u, const struct at *a)
{
	const float y = a->h * .09f, menu = a->h - 96 - 24 - 3 * ROW;

	word(u, a, y, 44);
	centered(u, a, u->title, y + 80, 22, WHITE);
	/* (what went wrong may be long: it ends where the menu begins) */
	u->clip1 = (int)((menu - 8) * a->s);
	lines(u, a, u->text, 32, y + 116, 15, GRAY);
	u->clip1 = u->h;
	card(u, a, menu, 3 * ROW);
	row(u, a, menu, 0, 3, tr(u, S_CHOOSE_WIFI), "", GRAY, UI_WIFI_PICK);
	row(u, a, menu, 1, 3, tr(u, S_PHONE), u->phone[UI_PHONE_MODEL].value, GRAY, UI_PHONE_PICK);
	row(u, a, menu, 2, 3, tr(u, S_POWER), "", GRAY, UI_POWER_PICK);
	button(u, a, tr(u, S_TRY_AGAIN), a->h - 96, UI_RETRY, BLUE, WHITE);
}

void
ui_draw(struct ui *u)
{
	const struct at a = layout(u);
	const float top = a.h * .07f;

	u->nspots = 0;
	u->clip0 = 0;
	u->clip1 = u->h;
	memset(u->px, 0, (size_t)u->w * (size_t)u->h * 4);
	switch (u->screen) {
	case UI_LANGUAGE:
		language_screen(u, &a, top);
		break;
	case UI_WELCOME:
		welcome_screen(u, &a);
		break;
	case UI_PHONE:
		phone_screen(u, &a, top);
		break;
	case UI_POWER:
		power_screen(u, &a, top);
		break;
	case UI_ERASE:
		erase_screen(u, &a, top);
		break;
	case UI_WAIT:
		word(u, &a, a.h * .24f, 58);
		centered(u, &a, u->title, a.h * .24f + 100, 22, WHITE);
		lines(u, &a, u->text, 40, a.h * .24f + 140, 16, GRAY);
		break;
	case UI_NETWORKS:
		networks(u, &a, top);
		break;
	case UI_PASSWORD:
		password(u, &a, top);
		break;
	case UI_WORK:
		work_screen(u, &a);
		break;
	case UI_ERROR:
		error_screen(u, &a);
		break;
	}
}

int
ui_at(const struct ui *u, int x, int y)
{
	for (int i = u->nspots - 1; i >= 0; i--) {
		if (x >= u->spots[i].x0 && x < u->spots[i].x1 && y >= u->spots[i].y0 && y < u->spots[i].y1) {
			return u->spots[i].what;
		}
	}
	return UI_NONE;
}
