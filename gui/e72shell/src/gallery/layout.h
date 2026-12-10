/* SPDX-License-Identifier: MIT */
/* layout.h: the gallery's list laid out in rows (gallery.c): each day a header row, then its files in rows of `cols`
 * across, every day from a new row. The item <-> row mapping, the moves between rows, the scrolling, the days. Plain
 * C without LVGL: the PC tests build it as it is. */
#ifndef E72_GLAYOUT_H
#define E72_GLAYOUT_H
#include <stdbool.h>
#include <stddef.h>

typedef struct {
	int first;	/* the row's first item; a header: the day's first item */
	int n;		/* the items in the row (first .. first + n - 1); a header: the day's items */
	int y, h;	/* the top and the height in pixels from the list's top */
	int day;	/* the day's place in the list: 0 for the first day, 1 for the next ... */
	bool head;	/* a day's header */
} glay_row_t;

typedef struct {
	glay_row_t * rows;
	int * row_of;	/* each item's row */
	int nrows, nitems, ndays, cols, height;
} glay_t;

/* the layout of n items; item i's day: *(const int *)((const char *)day + i * stride) (the items of a day follow
 * each other); false: no memory, the layout is then empty */
bool glay_build(glay_t * l, const int * day, size_t stride, int n, int cols, int row_h, int head_h);
void glay_free(glay_t * l);
/* the item a row above / below i: the nearest column (a short row: its last item), the headers skipped; i itself at
 * the top / bottom */
int glay_up(const glay_t * l, int i);
int glay_down(const glay_t * l, int i);
/* the first item of the day before / after item i's (dir -1 / +1); with none: the list's first / last item */
int glay_day_jump(const glay_t * l, int i, int dir);
/* the scroll position (the list's pixel at the top of an area `area` high) that shows item i's row, with its day's
 * header too when the header and the row fit in the area together, moved as little as possible from scroll */
int glay_scroll(const glay_t * l, int i, int scroll, int area);
/* the rows from *r0 up to *r1 - 1 meet the area at scroll */
void glay_rows_in(const glay_t * l, int scroll, int area, int * r0, int * r1);
/* the k-th item to look at (the worker): sel, then first .. last, then the ones after and before them in turn;
 * k from 0 up to 1 + (last - first + 1) + 2 * keep covers keep items on each side (out of the list: < 0 or >= n) */
int glay_order(int k, int sel, int first, int last);

/* days: the number of days since 1970-01-01 (proleptic Gregorian) */
int glay_days(int y, int m, int d);
void glay_civil(int day, int * y, int * m, int * d);
int glay_weekday(int day);	/* 0 Monday .. 6 Sunday */
enum { GDAY_TODAY, GDAY_YESTERDAY, GDAY_WEEK, GDAY_YEAR, GDAY_OTHER };
/* how a day header names the day: today, yesterday, a weekday (2 to 6 days ago), this year's date, a date with
 * the year */
int glay_day_kind(int day, int today);

#endif
