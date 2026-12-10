/* SPDX-License-Identifier: MIT */
/* layout.c: the gallery's list in rows with day headers, see layout.h. */
#include "layout.h"
#include <stdlib.h>
#include <string.h>

#define DAY(i) (*(const int *)((const char *)day + (size_t)(i) * stride))

void glay_free(glay_t * l) {
	free(l->rows);
	free(l->row_of);
	memset(l, 0, sizeof(*l));
}

bool glay_build(glay_t * l, const int * day, size_t stride, int n, int cols, int row_h, int head_h) {
	int nr = 0, nd = 0;
	glay_free(l);
	if(cols < 1) cols = 1;
	l->cols = cols;
	if(n <= 0) return true;
	for(int i = 0, j; i < n; i = j, nd++) {	/* a header and the day's rows */
		for(j = i + 1; j < n && DAY(j) == DAY(i); j++) {}
		nr += 1 + (j - i + cols - 1) / cols;
	}
	l->rows = malloc(sizeof(*l->rows) * (size_t)nr);
	l->row_of = malloc(sizeof(*l->row_of) * (size_t)n);
	if(!l->rows || !l->row_of) {
		glay_free(l);
		return false;
	}
	int r = 0, y = 0, d = 0;
	for(int i = 0, j; i < n; i = j, d++) {
		for(j = i + 1; j < n && DAY(j) == DAY(i); j++) {}
		l->rows[r++] = (glay_row_t){i, j - i, y, head_h, d, true};
		y += head_h;
		for(int k = i; k < j; k += cols) {
			int m = j - k < cols ? j - k : cols;
			for(int t = k; t < k + m; t++) l->row_of[t] = r;
			l->rows[r++] = (glay_row_t){k, m, y, row_h, d, false};
			y += row_h;
		}
	}
	l->nrows = nr;
	l->nitems = n;
	l->ndays = nd;
	l->height = y;
	return true;
}

static bool valid(const glay_t * l, int i) { return l->row_of && i >= 0 && i < l->nitems; }

/* the next row of items from r on in the direction dir (headers skipped), -1: none */
static int item_row(const glay_t * l, int r, int dir) {
	for(r += dir; r >= 0 && r < l->nrows; r += dir)
		if(!l->rows[r].head) return r;
	return -1;
}

static int move(const glay_t * l, int i, int dir) {
	if(!valid(l, i)) return i;
	int r = l->row_of[i], q = item_row(l, r, dir), col = i - l->rows[r].first;
	if(q < 0) return i;
	return l->rows[q].first + (col < l->rows[q].n ? col : l->rows[q].n - 1);
}

int glay_up(const glay_t * l, int i) { return move(l, i, -1); }
int glay_down(const glay_t * l, int i) { return move(l, i, 1); }

int glay_day_jump(const glay_t * l, int i, int dir) {
	if(!valid(l, i)) return i;
	int r = l->row_of[i];
	while(r > 0 && !l->rows[r].head) r--;	/* the day's header */
	for(r += dir; r >= 0 && r < l->nrows; r += dir)
		if(l->rows[r].head) return l->rows[r].first;
	return dir < 0 ? 0 : l->nitems - 1;
}

int glay_scroll(const glay_t * l, int i, int scroll, int area) {
	if(valid(l, i)) {
		int r = l->row_of[i], h = r, top = l->rows[r].y, bot = top + l->rows[r].h;
		while(h > 0 && !l->rows[h].head) h--;	/* the item's day header: on the screen too when it fits */
		if(l->rows[h].head && bot - l->rows[h].y <= area) top = l->rows[h].y;
		if(top < scroll) scroll = top;
		else if(bot > scroll + area) scroll = bot - area;
	}
	int max = l->height - area;
	if(scroll > max) scroll = max;
	return scroll < 0 ? 0 : scroll;
}

void glay_rows_in(const glay_t * l, int scroll, int area, int * r0, int * r1) {
	int lo = 0, hi = l->nrows;	/* the first row that ends below scroll */
	while(lo < hi) {
		int m = (lo + hi) / 2;
		if(l->rows[m].y + l->rows[m].h <= scroll) lo = m + 1;
		else hi = m;
	}
	*r0 = lo;
	while(hi < l->nrows && l->rows[hi].y < scroll + area) hi++;
	*r1 = hi;
}

int glay_order(int k, int sel, int first, int last) {
	if(k == 0) return sel;
	k--;
	if(k <= last - first) return first + k;
	k -= last - first + 1;
	return k & 1 ? first - 1 - k / 2 : last + 1 + k / 2;
}

/* H. Hinnant's days_from_civil and civil_from_days */
int glay_days(int y, int m, int d) {
	y -= m <= 2;
	int era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (unsigned)((153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1);
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int)doe - 719468;
}

void glay_civil(int day, int * y, int * m, int * d) {
	int z = day + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	*d = (int)(doy - (153 * mp + 2) / 5 + 1);
	*m = (int)(mp < 10 ? mp + 3 : mp - 9);
	*y = (int)yoe + era * 400 + (*m <= 2);
}

int glay_weekday(int day) { return (day % 7 + 7 + 3) % 7; }	/* 1970-01-01 was a Thursday */

int glay_day_kind(int day, int today) {
	int ago = today - day, y, ty, m, d;
	if(ago == 0) return GDAY_TODAY;
	if(ago == 1) return GDAY_YESTERDAY;
	if(ago >= 2 && ago <= 6) return GDAY_WEEK;
	glay_civil(day, &y, &m, &d);
	glay_civil(today, &ty, &m, &d);
	return y == ty ? GDAY_YEAR : GDAY_OTHER;
}
