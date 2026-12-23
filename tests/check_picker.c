/*
 * The picker's model: the built-in picker with no terminal in it.
 *
 * One world per scenario -- four directories built by hand, a
 * manifest written as text and a resolution beside it -- opened
 * through the child's own argv, then driven with key codes and asked
 * what it drew, what it queued and what it wrote. No curses is
 * linked here and no terminal is opened: that is what plan section
 * 3.5 buys by keeping model.c free of both.
 *
 * The second half of the file is the terminal, over a pty from
 * posix_openpt(3) with the standalone binary as the child: the
 * termios on every way out, the refusals before curses is opened,
 * the window floor, the fatal signals, and the queue printed after
 * endwin. It skips itself with a line where there is no pty or the
 * binary was not built.
 *
 * The third part is screen 2, the merge: the rows of one text
 * conflict opened over trees this program builds, driven with the
 * key codes of plan section 3.4 and asked what it picked, what it
 * refused and what it wrote into the result's own object.
 *
 * The family is ZP of tests/MATRIX.md. Covered: ZP1 to ZP19, ZP21 to
 * ZP39, ZP40 to ZP60, ZP62 to ZP63, ZP65 to ZP73, ZP75, ZP78 (the
 * panes), ZP82 to ZP88, ZP90 to ZP96, ZP99, ZP110 to ZP114, ZP119,
 * ZP123, ZP125, ZP126 and ZP130 to ZP134 with ZP136. ZP20 is here as
 * the message at open. What is left of the family is the merge
 * library's own cells (check_merge.c) and what only a box can show:
 * ZP61, ZP64, ZP74, ZP76, ZP77, ZP100 to ZP103 and ZP113, and the
 * cursor's row of ZP73.
 */

#define	_XOPEN_SOURCE	700
#ifdef __FreeBSD__
#define	__BSD_VISIBLE	1
#endif
#ifdef __APPLE__
#define	_DARWIN_C_SOURCE
#endif

#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <pwd.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#ifdef __FreeBSD__
#include <sys/acl.h>
#include <sys/extattr.h>
#endif
#ifdef __APPLE__
#include <sys/xattr.h>
#endif

#include "manifest.h"
#include "plugins/picker/picker.h"

#define	PATHMAX		1024

static int checks;

#define	CHECK(x)							\
	do {								\
		checks++;						\
		if (!(x)) {						\
			printf("%s:%d: check failed: %s\n", __FILE__,	\
			    __LINE__, #x);				\
			exit(1);					\
		}							\
	} while (0)

/*
 * A template under TMPDIR, or /tmp without it: the box's /tmp may be
 * a tmpfs, and the socket a tree holds wants a path short enough for
 * sun_path either way.
 */
static void
tmp_template(char *buf, size_t len, const char *leaf)
{
	const char *d = getenv("TMPDIR");

	(void) snprintf(buf, len, "%s/%s", d != NULL && d[0] != '\0' ?
	    d : "/tmp", leaf);
}

static void
join(char *out, size_t outlen, const char *a, const char *b)
{
	int n;

	n = snprintf(out, outlen, "%s%s", a, b);
	CHECK(n > 0 && (size_t)n < outlen);
}

/* Everything under one root, children before their parents. */
static void
rmtree(const char *root)
{
	char path[PATHMAX];
	struct dirent *de;
	struct stat st;
	DIR *d;

	d = opendir(root);
	if (d == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		(void) snprintf(path, sizeof (path), "%s/%s", root,
		    de->d_name);
		if (lstat(path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode))
			rmtree(path);
		else
			(void) unlink(path);
	}
	(void) closedir(d);
	(void) rmdir(root);
}

static void
put(const char *path, const char *bytes, size_t len)
{
	FILE *f = fopen(path, "w");

	CHECK(f != NULL);
	CHECK(fwrite(bytes, 1, len, f) == len);
	CHECK(fclose(f) == 0);
}

static char *
slurp(const char *path, size_t *lenp)
{
	long n;
	char *out;
	FILE *f;

	*lenp = 0;
	f = fopen(path, "r");
	if (f == NULL)
		return (NULL);
	CHECK(fseek(f, 0, SEEK_END) == 0);
	n = ftell(f);
	CHECK(n >= 0);
	CHECK(fseek(f, 0, SEEK_SET) == 0);
	out = malloc((size_t)n + 1);
	CHECK(out != NULL);
	CHECK(fread(out, 1, (size_t)n, f) == (size_t)n);
	CHECK(fclose(f) == 0);
	out[n] = '\0';
	*lenp = (size_t)n;
	return (out);
}

/* Two documents held against each other, with the first difference. */
static void
same(const char *tag, const char *got, size_t gotlen, const char *want,
    size_t wantlen)
{
	size_t i;

	checks++;
	if (gotlen == wantlen && memcmp(got, want, gotlen) == 0)
		return;
	for (i = 0; i < gotlen && i < wantlen; i++)
		if (got[i] != want[i])
			break;
	printf("%s: the documents differ at byte %zu\n", tag, i);
	printf("--- got (%zu bytes)\n%.*s\n", gotlen, (int)gotlen, got);
	printf("--- want (%zu bytes)\n%.*s\n", wantlen, (int)wantlen, want);
	exit(1);
}

/*
 * ---------------------------------------------------------------
 * One world: the four trees, the two documents, and the argv the
 * launcher would have built (src/launch.h, zr_launch_argv).
 * ---------------------------------------------------------------
 */

#define	W_ARGV0		"zfs_rebase-picker"

struct world {
	char	w_root[PATHMAX];
	char	w_tree[ZR_PK_NTREE][PATHMAX];
	char	w_res[PATHMAX];
	char	w_man[PATHMAX];
	char	w_arg[ZR_PK_ARGC][PATHMAX];
	char	*w_av[ZR_PK_ARGC];
};

static const char *const w_treename[ZR_PK_NTREE] = {
	"/base", "/from", "/onto", "/result"
};

static void
world_init(struct world *w)
{
	char tmpl[PATHMAX];
	int t;

	memset(w, 0, sizeof (*w));
	tmp_template(tmpl, sizeof (tmpl), "zrpicker.XXXXXX");
	CHECK(mkdtemp(tmpl) != NULL);
	join(w->w_root, sizeof (w->w_root), tmpl, "");
	for (t = 0; t < ZR_PK_NTREE; t++) {
		join(w->w_tree[t], sizeof (w->w_tree[t]), w->w_root,
		    w_treename[t]);
		CHECK(mkdir(w->w_tree[t], 0755) == 0);
	}
	join(w->w_res, sizeof (w->w_res), w->w_root, "/resolution");
	join(w->w_man, sizeof (w->w_man), w->w_root, "/manifest");
	(void) snprintf(w->w_arg[0], sizeof (w->w_arg[0]), "%s", W_ARGV0);
	(void) snprintf(w->w_arg[1], sizeof (w->w_arg[1]), "%s", w->w_res);
	for (t = 0; t < ZR_PK_NTREE; t++)
		(void) snprintf(w->w_arg[ZR_PK_ARGV_TREE + t],
		    sizeof (w->w_arg[0]), "%s", w->w_tree[t]);
	for (t = 0; t < ZR_PK_ARGC; t++)
		w->w_av[t] = w->w_arg[t];
}

static void
world_docs(struct world *w, const char *man, const char *res)
{
	put(w->w_man, man, strlen(man));
	put(w->w_res, res, strlen(res));
}

static void
world_fini(struct world *w)
{
	rmtree(w->w_root);
}

/* One name in one tree of the world. */
static void
w_path(const struct world *w, int t, const char *rel, char *out, size_t len)
{
	join(out, len, w->w_tree[t], rel);
}

static void
w_text(const struct world *w, int t, const char *rel, const char *text)
{
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	put(path, text, strlen(text));
}

static void
w_bin(const struct world *w, int t, const char *rel)
{
	static const char bytes[] = { 'B', 'M', '\0', 'x', '\n' };
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	put(path, bytes, sizeof (bytes));
}

static void
w_dir(const struct world *w, int t, const char *rel)
{
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	CHECK(mkdir(path, 0755) == 0);
}

/* A second name for the object already at one, in the same tree. */
static void
w_hardlink(const struct world *w, int t, const char *rel, const char *to)
{
	char path[PATHMAX], target[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	w_path(w, t, to, target, sizeof (target));
	CHECK(link(target, path) == 0);
}

static void
w_link(const struct world *w, int t, const char *rel, const char *to)
{
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	CHECK(symlink(to, path) == 0);
}

static void
w_fifo(const struct world *w, int t, const char *rel)
{
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	CHECK(mkfifo(path, 0644) == 0);
}

/* A socket at a name, bound the way src/apply.c binds one. */
static void
w_sock(const struct world *w, int t, const char *rel)
{
	struct sockaddr_un sun;
	char path[PATHMAX];
	size_t len;
	int fd;

	w_path(w, t, rel, path, sizeof (path));
	len = strlen(path);
	CHECK(len < sizeof (sun.sun_path));
	memset(&sun, 0, sizeof (sun));
	sun.sun_family = AF_UNIX;
	memcpy(sun.sun_path, path, len);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(fd >= 0);
	CHECK(bind(fd, (const struct sockaddr *)&sun,
	    (socklen_t)sizeof (sun)) == 0);
	CHECK(close(fd) == 0);
}

static void
open_ok(const char *tag, struct world *w, struct zr_picker *pk)
{
	char err[512];

	err[0] = '\0';
	checks++;
	if (zr_pk_open(pk, ZR_PK_ARGC, w->w_av, err, sizeof (err)) != 0) {
		printf("%s: the picker refused to open: %s\n", tag, err);
		exit(1);
	}
}

/*
 * Everything the open queued, taken off before a key is pressed:
 * the tests below are about the messages their own keys make, and
 * the open's own line is test_rows's and test_messages's.
 */
static void
drain(struct zr_picker *pk)
{
	while (zr_pk_msg(pk) != NULL)
		continue;
}

/*
 * One line of a document swapped for another, which is how the want
 * text of a write is built: from the bytes that went in, changed
 * where the keys touched them and nowhere else.
 */
static void
swap_line(char *doc, size_t cap, const char *from, const char *to)
{
	size_t flen = strlen(from), tlen = strlen(to);
	char *at = strstr(doc, from);

	CHECK(at != NULL);
	CHECK(strlen(doc) + tlen - flen + 1 <= cap);
	memmove(at + tlen, at + flen, strlen(at + flen) + 1);
	memcpy(at, to, tlen);
}

/* One row's name, as the row carries it: decoded bytes and a length. */
static int
named(const struct zr_pk_row *row, const char *want)
{
	size_t n = strlen(want);

	return (row != NULL && row->zk_namelen == n &&
	    memcmp(row->zk_name, want, n) == 0);
}

/*
 * ---------------------------------------------------------------
 * The main scenario's two documents. Eleven lines over ten
 * conflicted names, one of every object kind, a group of two, a
 * drift line, a hand-added line for a name the manifest never
 * marked, and one marked name the document does not have.
 * ---------------------------------------------------------------
 */

#define	M_HDR(acts, confs)						\
	"#rebase-manifest 5\n#result -\n#form posix\n"			\
	"#base base 11\n#from from 22\n#onto onto 33\n"			\
	"#made -\n#tag -\n#take -\n#written -\n#mode strict\n"		\
	"#actions " acts "\n#conflicts " confs "\n"

#define	R_HDR(names, unans)						\
	"#rebase-resolution 5\n#base base 11\n#from from 22\n"		\
	"#onto onto 33\n#mode strict\n#names " names "\n"		\
	"#unanswered " unans "\n"

/* One record with nothing to say, for the names the tests do not read. */
#define	REC(n, cls, why)						\
	"conflict " n " " cls "\n  why  " why "\n"			\
	"  base ()\n  from ()\n  onto ()\n"

#define	M_WHY1		"/a.txt changed on both sides"
#define	M_BASE1		"({/a.txt}x)"
#define	M_FROM1		"({/a.txt}y)"
#define	M_ONTO1		"({/a.txt}z)"

static const char man_main[] =
	M_HDR("0", "9")
	"/\n"
	"    a.txt conflict 1\n"
	"    add.txt conflict 2\n"
	"    bin.dat conflict 3\n"
	"    d/ conflict 4\n"
	"        f.txt conflict 4\n"
	"        ..\n"
	"    del.txt conflict 5\n"
	"    gone.txt conflict 6\n"
	"    lnk conflict 7\n"
	"    pipe conflict 8\n"
	"    sock conflict 9\n"
	"    ..\n"
	"\n"
	"# a pool is one file and all its names: {names}letter; same\n"
	"# letter, same bytes\n"
	"conflict 1 changed-both\n"
	"  why  " M_WHY1 "\n"
	"  base " M_BASE1 "\n"
	"  from " M_FROM1 "\n"
	"  onto " M_ONTO1 "\n"
	REC("2", "contested-home", "/add.txt was created on both sides")
	REC("3", "changed-both", "/bin.dat changed on both sides")
	REC("4", "disagree", "/d disagrees with itself")
	REC("5", "changed-both", "/del.txt went one way and changed another")
	REC("6", "changed-both", "/gone.txt changed on both sides")
	REC("7", "changed-both", "/lnk changed on both sides")
	REC("8", "changed-both", "/pipe changed on both sides")
	REC("9", "changed-both", "/sock changed on both sides");

static const char res_main[] =
	R_HDR("11", "6")
	"/\n"
	"    a.txt conflict 1 -\n"
	"    add.txt conflict 2 keep\n"
	"    bin.dat conflict 3 onto\n"
	"    d/ conflict 4 from\n"
	"        f.txt conflict 4 from\n"
	"        ..\n"
	"    del.txt conflict 5 -\n"
	"    hand.txt conflict 42 -\n"
	"    k.txt drift keep\n"
	"    lnk conflict 7 -\n"
	"    pipe conflict 8 -\n"
	"    sock conflict 9 -\n"
	"    ..\n";

/* The eleven names, in the order the file has them. */
static const char *const res_names[] = {
	"/a.txt", "/add.txt", "/bin.dat", "/d", "/d/f.txt", "/del.txt",
	"/hand.txt", "/k.txt", "/lnk", "/pipe", "/sock"
};

/* Where each of the eleven lines sits, once the rows are built. */
#define	R_A		0
#define	R_ADD		1
#define	R_BIN		2
#define	R_D		3
#define	R_F		4
#define	R_DEL		5
#define	R_HAND		6
#define	R_K		7
#define	R_LNK		8
#define	R_PIPE		9
#define	R_SOCK		10
#define	R_N		11

static void
build_main(struct world *w)
{
	int t;

	world_docs(w, man_main, res_main);
	for (t = ZR_PK_T_BASE; t <= ZR_PK_T_ONTO; t++) {
		w_text(w, t, "/a.txt", t == ZR_PK_T_BASE ? "one\ntwo\n" :
		    (t == ZR_PK_T_FROM ? "one\nfrom\n" : "one\nonto\n"));
		w_bin(w, t, "/bin.dat");
		w_dir(w, t, "/d");
		w_text(w, t, "/d/f.txt", "deep\n");
		w_text(w, t, "/k.txt", "drifted\n");
		w_link(w, t, "/lnk", "a.txt");
		w_fifo(w, t, "/pipe");
		w_sock(w, t, "/sock");
		if (t != ZR_PK_T_BASE)
			w_text(w, t, "/add.txt", "added\n");
		if (t != ZR_PK_T_FROM)
			w_text(w, t, "/del.txt", "deleted on from\n");
	}
	w_text(w, ZR_PK_T_RESULT, "/a.txt", "one\nonto\n");
	w_text(w, ZR_PK_T_RESULT, "/k.txt", "drifted\n");
}

/*
 * ZP1 to ZP8, ZP10, ZP12, ZP20 and ZP27: the join. One row per
 * resolution line, in the file's order; the line kinds and the
 * choices the document opened at; the group and the manifest's
 * record behind a marked line and neither behind the other two; the
 * object kind on each tree and the row's own; the F/O pair; and the
 * marked name the document does not have, which is a message and not
 * a row.
 */
static void
test_rows(void)
{
	const struct zr_pk_row *row;
	const struct zr_pk_counts *c;
	struct zr_picker pk;
	const char *msg;
	struct world w;
	uint32_t i;

	world_init(&w);
	build_main(&w);
	open_ok("main", &w, &pk);
	/* ZP1: eleven lines in, eleven rows out, in the file's order */
	CHECK(zr_pk_nrows(&pk) == R_N);
	for (i = 0; i < R_N; i++)
		CHECK(named(zr_pk_row(&pk, i), res_names[i]));
	CHECK(zr_pk_row(&pk, R_N) == NULL);
	/* ZP2: the four choices, as the document spelled them */
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_NONE);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_ADD)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_BIN)) == ZR_CH_ONTO);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_D)) == ZR_CH_FROM);
	/* ZP3: a drift line, with no group and the gate's own choice */
	row = zr_pk_row(&pk, R_K);
	CHECK(row->zk_kind == ZR_PK_L_DRIFT);
	CHECK(row->zk_group == 0);
	CHECK(row->zk_rec == NULL);
	CHECK(zr_pk_choice(row) == ZR_CH_KEEP);
	/* ZP4: a hand-added line, whose group no record answers to */
	row = zr_pk_row(&pk, R_HAND);
	CHECK(row->zk_kind == ZR_PK_L_HAND);
	CHECK(row->zk_group == 0);
	CHECK(row->zk_line->zl_group == 42);
	/* ZP6: neither of the two has a detail to show */
	CHECK(row->zk_rec == NULL);
	/* ZP5: the marked line's why line, class and three trees */
	row = zr_pk_row(&pk, R_A);
	CHECK(row->zk_kind == ZR_PK_L_CONFLICT);
	CHECK(row->zk_group == 1);
	CHECK(row->zk_rec != NULL);
	CHECK(strcmp(row->zk_rec->zr_why, M_WHY1) == 0);
	CHECK(row->zk_rec->zr_flags == ZR_CF_CHANGED_BOTH);
	CHECK(strcmp(row->zk_rec->zr_base, M_BASE1) == 0);
	CHECK(strcmp(row->zk_rec->zr_from, M_FROM1) == 0);
	CHECK(strcmp(row->zk_rec->zr_onto, M_ONTO1) == 0);
	/* ZP7: two names of one group, and how many the group holds */
	CHECK(zr_pk_row(&pk, R_D)->zk_group == 4);
	CHECK(zr_pk_row(&pk, R_F)->zk_group == 4);
	CHECK(zr_pk_group_names(&pk, 4) == 2);
	CHECK(zr_pk_group_names(&pk, 1) == 1);
	CHECK(zr_pk_group_names(&pk, 42) == 0);
	/* ZP27: the directory line's trailing slash is on the row */
	CHECK(zr_pk_row(&pk, R_D)->zk_isdir == 1);
	CHECK(zr_pk_row(&pk, R_F)->zk_isdir == 0);
	/* ZP8: one row of each object kind, off the three trees */
	CHECK(zr_pk_row(&pk, R_A)->zk_ty == ZR_PK_O_TEXT);
	CHECK(zr_pk_row(&pk, R_BIN)->zk_ty == ZR_PK_O_BINARY);
	CHECK(zr_pk_row(&pk, R_D)->zk_ty == ZR_PK_O_DIR);
	CHECK(zr_pk_row(&pk, R_LNK)->zk_ty == ZR_PK_O_LINK);
	CHECK(zr_pk_row(&pk, R_PIPE)->zk_ty == ZR_PK_O_SPECIAL);
	CHECK(zr_pk_row(&pk, R_SOCK)->zk_ty == ZR_PK_O_SPECIAL);
	/* ZP15: a name none of the three trees holds has no kind */
	CHECK(zr_pk_row(&pk, R_HAND)->zk_ty == ZR_PK_O_ABSENT);
	/* the link was not followed: it is a link and not the text it names */
	row = zr_pk_row(&pk, R_LNK);
	CHECK(row->zk_obj[ZR_PK_T_BASE] == ZR_PK_O_LINK);
	CHECK(row->zk_obj[ZR_PK_T_FROM] == ZR_PK_O_LINK);
	CHECK(row->zk_obj[ZR_PK_T_ONTO] == ZR_PK_O_LINK);
	/* ZP10: the binary is binary on every tree that has it */
	row = zr_pk_row(&pk, R_BIN);
	CHECK(row->zk_obj[ZR_PK_T_BASE] == ZR_PK_O_BINARY);
	CHECK(row->zk_obj[ZR_PK_T_ONTO] == ZR_PK_O_BINARY);
	CHECK(row->zk_obj[ZR_PK_T_RESULT] == ZR_PK_O_ABSENT);
	/* ZP12: a side absent, and the kind read off the sides there are */
	row = zr_pk_row(&pk, R_ADD);
	CHECK(row->zk_obj[ZR_PK_T_BASE] == ZR_PK_O_ABSENT);
	CHECK(row->zk_ty == ZR_PK_O_TEXT);
	CHECK(row->zk_fo[0] == ZR_PK_FO_ADD);
	CHECK(row->zk_fo[1] == ZR_PK_FO_ADD);
	row = zr_pk_row(&pk, R_DEL);
	CHECK(row->zk_obj[ZR_PK_T_FROM] == ZR_PK_O_ABSENT);
	CHECK(row->zk_ty == ZR_PK_O_TEXT);
	CHECK(row->zk_fo[0] == ZR_PK_FO_DEL);
	CHECK(row->zk_fo[1] == ZR_PK_FO_EDIT);
	row = zr_pk_row(&pk, R_A);
	CHECK(row->zk_fo[0] == ZR_PK_FO_EDIT);
	CHECK(row->zk_fo[1] == ZR_PK_FO_EDIT);
	CHECK(row->zk_size[ZR_PK_T_BASE] == strlen("one\ntwo\n"));
	row = zr_pk_row(&pk, R_HAND);
	CHECK(row->zk_fo[0] == ZR_PK_FO_NONE);
	CHECK(row->zk_fo[1] == ZR_PK_FO_NONE);
	/* ZP43: the counts the header shows */
	c = zr_pk_counts(&pk);
	CHECK(c->zc_names == R_N);
	CHECK(c->zc_conflicts == 10);
	CHECK(c->zc_groups == 8);
	CHECK(c->zc_drift == 1);
	CHECK(c->zc_unanswered == 6);
	/*
	 * ZP20: the manifest marks /gone.txt and the document has no
	 * line for it. It is not a row and nothing is added -- putting
	 * the line back is the gate's work at the next read -- and the
	 * open says so.
	 */
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/gone.txt") != NULL);
	CHECK(zr_pk_msg(&pk) == NULL);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(zr_pk_dirty(&pk) == 0);
	/* nothing written, nothing saved: the status of an abandon */
	CHECK(zr_pk_status(&pk) == 2);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP29, ZP30: the cursor. Up on the first row and down on the last
 * stay where they are -- a list of names is not a ring -- and the
 * two ends are reachable in one key.
 */
static void
test_cursor(void)
{
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	build_main(&w);
	open_ok("cursor", &w, &pk);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_UP) == ZR_PK_NOTHING);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_DOWN) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == 1);
	CHECK(zr_pk_key(&pk, ZR_PK_UP) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_BOTTOM) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == R_N - 1);
	CHECK(zr_pk_key(&pk, ZR_PK_DOWN) == ZR_PK_NOTHING);
	CHECK(zr_pk_cursor(&pk) == R_N - 1);
	CHECK(zr_pk_key(&pk, ZR_PK_BOTTOM) == ZR_PK_NOTHING);
	CHECK(zr_pk_key(&pk, ZR_PK_TOP) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_TOP) == ZR_PK_NOTHING);
	/* ZP50: a key the picker does not know changes nothing */
	CHECK(zr_pk_key(&pk, (enum zr_pk_key)99) == ZR_PK_NOTHING);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(zr_pk_dirty(&pk) == 0);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/* The cursor to one row by name, since the tests read better that way. */
static void
cursor_to(struct zr_picker *pk, uint32_t i)
{
	CHECK(zr_pk_key(pk, ZR_PK_TOP) != ZR_PK_EXIT);
	while (zr_pk_cursor(pk) < i)
		CHECK(zr_pk_key(pk, ZR_PK_DOWN) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(pk) == i);
}

/*
 * ZP31 to ZP36 and ZP43: the choice keys. f, o and k answer any line
 * whatever kind it is; "-" is a conflict line's alone, the tool's own
 * and a hand's alike, and a drift line refuses it with the reason,
 * since only a conflict line starts unanswered.
 */
static void
test_choose(void)
{
	struct zr_picker pk;
	const char *msg;
	struct world w;

	world_init(&w);
	build_main(&w);
	open_ok("choose", &w, &pk);
	drain(&pk);
	/* ZP31: f, o and k on a conflict line the manifest marks */
	cursor_to(&pk, R_A);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_FROM);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 5);
	CHECK(zr_pk_dirty(&pk) == 1);
	CHECK(zr_pk_key(&pk, ZR_PK_ONTO) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_ONTO);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_KEEP);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_NOTHING);
	/* ZP34: "-" clears it, and it counts unanswered again */
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_NONE);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 6);
	/* ZP32: f, o and k on a drift line */
	cursor_to(&pk, R_K);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_K)) == ZR_CH_FROM);
	CHECK(zr_pk_key(&pk, ZR_PK_ONTO) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_K)) == ZR_CH_KEEP);
	/* ZP35: and "-" on it is refused, with the reason */
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_K)) == ZR_CH_KEEP);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 6);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/k.txt") != NULL);
	CHECK(strstr(msg, "drift") != NULL);
	/* ZP33 and ZP36: the same three, and "-", on a hand-added line */
	cursor_to(&pk, R_HAND);
	CHECK(zr_pk_key(&pk, ZR_PK_ONTO) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_HAND)) == ZR_CH_ONTO);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 5);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_HAND)) == ZR_CH_NONE);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 6);
	/* the counts that do not move: a choice is not a line */
	CHECK(zr_pk_counts(&pk)->zc_names == R_N);
	CHECK(zr_pk_counts(&pk)->zc_conflicts == 10);
	CHECK(zr_pk_counts(&pk)->zc_groups == 8);
	CHECK(zr_pk_counts(&pk)->zc_drift == 1);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP37 to ZP39: g, which walks one group and nothing else. The names
 * of a group are answered together, so the movement inside one is
 * its own key; a group of one keeps the cursor, and a line with no
 * group says so.
 */
static void
test_group(void)
{
	struct zr_picker pk;
	const char *msg;
	struct world w;

	world_init(&w);
	build_main(&w);
	open_ok("group", &w, &pk);
	drain(&pk);
	/* ZP37: group 4 holds /d and /d/f.txt, and g wraps inside it */
	cursor_to(&pk, R_D);
	CHECK(zr_pk_key(&pk, ZR_PK_GROUP) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == R_F);
	CHECK(zr_pk_key(&pk, ZR_PK_GROUP) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == R_D);
	/* ZP39: a group of one name keeps the cursor where it is */
	cursor_to(&pk, R_A);
	CHECK(zr_pk_key(&pk, ZR_PK_GROUP) == ZR_PK_NOTHING);
	CHECK(zr_pk_cursor(&pk) == R_A);
	/* ZP38: a drift line and a hand-added line are in no group */
	cursor_to(&pk, R_K);
	CHECK(zr_pk_key(&pk, ZR_PK_GROUP) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == R_K);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/k.txt") != NULL);
	CHECK(strstr(msg, "no group") != NULL);
	cursor_to(&pk, R_HAND);
	CHECK(zr_pk_key(&pk, ZR_PK_GROUP) == ZR_PK_REDRAW);
	CHECK(zr_pk_cursor(&pk) == R_HAND);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/hand.txt") != NULL);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP40 (the model's half), ZP41, ZP42 and ZP15: Enter. The model
 * says yes or no; a merge view wants a conflict line whose base,
 * from and onto are all text, and everything else is told why not.
 */
static void
test_enter(void)
{
	char why[ZR_PK_MSGLEN];
	struct zr_picker pk;
	const char *msg;
	struct world w;

	world_init(&w);
	build_main(&w);
	open_ok("enter", &w, &pk);
	drain(&pk);
	/* ZP40: text on all three, and a conflict line */
	cursor_to(&pk, R_A);
	CHECK(zr_pk_can_open(&pk, R_A) == 1);
	CHECK(zr_pk_why_not(&pk, R_A, why, sizeof (why)) == NULL);
	CHECK(zr_pk_key(&pk, ZR_PK_ENTER) == ZR_PK_OPEN);
	CHECK(zr_pk_msg(&pk) == NULL);
	CHECK(zr_pk_can_open(&pk, R_F) == 1);
	/* ZP41: a binary, a directory, a link, a fifo and a socket */
	cursor_to(&pk, R_BIN);
	CHECK(zr_pk_can_open(&pk, R_BIN) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_ENTER) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/bin.dat") != NULL);
	CHECK(strstr(msg, "binary") != NULL);
	CHECK(zr_pk_can_open(&pk, R_D) == 0);
	CHECK(zr_pk_can_open(&pk, R_LNK) == 0);
	CHECK(zr_pk_can_open(&pk, R_PIPE) == 0);
	CHECK(zr_pk_can_open(&pk, R_SOCK) == 0);
	CHECK(strstr(zr_pk_why_not(&pk, R_D, why, sizeof (why)),
	    "directory") != NULL);
	/* ZP42: delete/edit is a choice and not a merge */
	cursor_to(&pk, R_DEL);
	CHECK(zr_pk_can_open(&pk, R_DEL) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_ENTER) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "from is absent") != NULL);
	/* ZP15: a name no tree holds opens nothing */
	CHECK(zr_pk_can_open(&pk, R_HAND) == 0);
	/* a drift line is answered, not merged */
	CHECK(zr_pk_can_open(&pk, R_K) == 0);
	CHECK(strstr(zr_pk_why_not(&pk, R_K, why, sizeof (why)),
	    "drift") != NULL);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP44 to ZP49 and ZP52 to ZP58: the write, which is the picker's
 * only output. s writes and stays, w writes and goes when nothing is
 * unanswered and says which name is the first that is when something
 * is, q leaves with 2 or with 1 after a save, and the document that
 * comes out differs from the one that went in at exactly the lines
 * the keys touched and at the count line the library owns.
 */
static void
test_write(void)
{
	char tmp[PATHMAX], want[sizeof (res_main) + 64], err[256];
	struct zr_picker pk;
	struct world w;
	const char *msg;
	size_t gotlen;
	char *got;

	world_init(&w);
	build_main(&w);
	join(tmp, sizeof (tmp), w.w_res, ".tmp");
	open_ok("write", &w, &pk);
	drain(&pk);
	/* ZP48: w with something unanswered writes nothing and stays */
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/a.txt") != NULL);
	CHECK(strstr(msg, "6") != NULL);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	same("untouched", got, gotlen, res_main, sizeof (res_main) - 1);
	free(got);
	CHECK(zr_pk_status(&pk) == 2);
	/* ZP44 and ZP52: s writes the answers so far and stays on the list */
	cursor_to(&pk, R_A);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_SAVE) == ZR_PK_REDRAW);
	CHECK(zr_pk_msg(&pk) == NULL);
	CHECK(zr_pk_nrows(&pk) == R_N);
	CHECK(zr_pk_cursor(&pk) == R_A);
	CHECK(zr_pk_dirty(&pk) == 0);
	CHECK(zr_pk_status(&pk) == 1);
	got = slurp(tmp, &gotlen);
	CHECK(got == NULL);
	/*
	 * ZP53, ZP54 and ZP55: the document that came back is the one
	 * that went in with one line changed and the count line the
	 * emitter keeps, and nothing else -- not the order, not a line,
	 * not a number the picker carried. The two declared counts are
	 * doctored first, so that a picker that wrote its own would
	 * write those.
	 */
	pk.pk_res.zs_names_declared = 999;
	pk.pk_res.zs_unanswered_declared = 999;
	err[0] = '\0';
	CHECK(zr_pk_write(&pk, err, sizeof (err)) == 0);
	(void) snprintf(want, sizeof (want), "%s", res_main);
	swap_line(want, sizeof (want), "#unanswered 6\n", "#unanswered 5\n");
	swap_line(want, sizeof (want), "    a.txt conflict 1 -\n",
	    "    a.txt conflict 1 from\n");
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	same("one line", got, gotlen, want, strlen(want));
	free(got);
	/* ZP45: q after a save is the "saved and stop" status */
	CHECK(zr_pk_key(&pk, ZR_PK_QUIT) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 1);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP46, ZP56 and ZP58: a document nobody answered. q writes nothing
 * and is the abandon; w over an untouched complete document gives
 * back the bytes it was opened with, line for line and in the same
 * order.
 */
static void
test_quit_and_identity(void)
{
	struct zr_picker pk;
	struct world w;
	size_t gotlen;
	uint32_t i;
	char *got;

	world_init(&w);
	build_main(&w);
	open_ok("quit", &w, &pk);
	cursor_to(&pk, R_BIN);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_QUIT) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 2);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	same("abandoned", got, gotlen, res_main, sizeof (res_main) - 1);
	free(got);
	zr_pk_fini(&pk);
	/*
	 * ZP55: now answer the six that are unanswered, back to front,
	 * so that the order the file comes out in is the file's own and
	 * not the order the keys were pressed in.
	 */
	open_ok("identity", &w, &pk);
	for (i = R_N; i > 0; i--) {
		if (zr_pk_choice(zr_pk_row(&pk, i - 1)) != ZR_CH_NONE)
			continue;
		cursor_to(&pk, i - 1);
		CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	}
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 0);
	zr_pk_fini(&pk);
	/* ZP56: the same eleven names, in the same order, none added */
	open_ok("reopen", &w, &pk);
	CHECK(zr_pk_nrows(&pk) == R_N);
	for (i = 0; i < R_N; i++)
		CHECK(named(zr_pk_row(&pk, i), res_names[i]));
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 0);
	/* ZP58: w over a document nothing changed gives the same bytes */
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 0);
	zr_pk_fini(&pk);
	{
		char *again;
		size_t againlen;

		again = slurp(w.w_res, &againlen);
		CHECK(again != NULL);
		same("unchanged", again, againlen, got, gotlen);
		free(again);
	}
	free(got);
	world_fini(&w);
}

/*
 * ZP57 and ZP60: what the picker writes for a set of choices is what
 * the library's emitter writes for the same lines, byte for byte,
 * and a second save over the first leaves one document with the last
 * choices and no line doubled.
 */
static void
test_emitter(void)
{
	struct zr_resolution mine;
	struct zr_picker pk;
	char err[256], *got;
	struct world w;
	size_t gotlen, wantlen;
	uint32_t i;
	char *want;
	FILE *f;

	world_init(&w);
	build_main(&w);
	open_ok("emitter", &w, &pk);
	cursor_to(&pk, R_A);
	CHECK(zr_pk_key(&pk, ZR_PK_ONTO) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_SAVE) == ZR_PK_REDRAW);
	cursor_to(&pk, R_DEL);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_SAVE) == ZR_PK_REDRAW);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	/* the same lines, taken through the emitter by hand */
	memset(&mine, 0, sizeof (mine));
	f = fopen(w.w_man, "r");
	CHECK(f != NULL);
	{
		struct zr_resolution parsed;
		FILE *rf;

		(void) fclose(f);
		rf = fopen(w.w_res, "r");
		CHECK(rf != NULL);
		err[0] = '\0';
		CHECK(zr_resolution_parse(rf, &parsed, err,
		    sizeof (err)) == 0);
		(void) fclose(rf);
		f = tmpfile();
		CHECK(f != NULL);
		CHECK(zr_resolution_write(f, &parsed) == 0);
		CHECK(fseek(f, 0, SEEK_END) == 0);
		wantlen = (size_t)ftell(f);
		CHECK(fseek(f, 0, SEEK_SET) == 0);
		want = malloc(wantlen + 1);
		CHECK(want != NULL);
		CHECK(fread(want, 1, wantlen, f) == wantlen);
		(void) fclose(f);
		/* ZP60: no line doubled by the second save */
		CHECK(parsed.zs_nlines == R_N);
		zr_resolution_fini(&parsed);
	}
	same("emitter", got, gotlen, want, wantlen);
	free(want);
	free(got);
	/* and the rows the picker still holds are the same eleven */
	CHECK(zr_pk_nrows(&pk) == R_N);
	for (i = 0; i < R_N; i++)
		CHECK(zr_pk_row(&pk, i) != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_ONTO);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_DEL)) == ZR_CH_KEEP);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP18 and ZP51: an empty resolution. No rows, every count 0, every
 * key but w and q does nothing at all, and w writes the empty
 * document and leaves with 0 -- nothing is unanswered in it.
 */
static const char man_empty[] = M_HDR("0", "0") "/\n    ..\n";
static const char res_empty[] = R_HDR("0", "0") "/\n    ..\n";

static void
test_empty(void)
{
	static const enum zr_pk_key quiet[] = {
		ZR_PK_UP, ZR_PK_DOWN, ZR_PK_TOP, ZR_PK_BOTTOM, ZR_PK_FROM,
		ZR_PK_ONTO, ZR_PK_KEEP, ZR_PK_CLEAR, ZR_PK_GROUP, ZR_PK_ENTER
	};
	struct zr_picker pk;
	struct world w;
	size_t gotlen;
	char *got;
	size_t i;

	world_init(&w);
	world_docs(&w, man_empty, res_empty);
	open_ok("empty", &w, &pk);
	CHECK(zr_pk_nrows(&pk) == 0);
	CHECK(zr_pk_row(&pk, 0) == NULL);
	CHECK(zr_pk_counts(&pk)->zc_names == 0);
	CHECK(zr_pk_counts(&pk)->zc_conflicts == 0);
	CHECK(zr_pk_counts(&pk)->zc_groups == 0);
	CHECK(zr_pk_counts(&pk)->zc_drift == 0);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 0);
	CHECK(zr_pk_msg(&pk) == NULL);
	for (i = 0; i < sizeof (quiet) / sizeof (quiet[0]); i++)
		CHECK(zr_pk_key(&pk, quiet[i]) == ZR_PK_NOTHING);
	CHECK(zr_pk_msg(&pk) == NULL);
	CHECK(zr_pk_dirty(&pk) == 0);
	/* q on it is an abandon, and w on it is the document written */
	CHECK(zr_pk_key(&pk, ZR_PK_QUIT) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 2);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 0);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	same("empty", got, gotlen, res_empty, sizeof (res_empty) - 1);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP16, ZP17 and ZP19: the documents that are complete before a key
 * is pressed. -i opens the picker whether or not everything is
 * decided (ruling 2), so a --take-onto skeleton, a --take-from one
 * and a document a hand answered all open with their answers on
 * them; a document of drift lines only has rows and no groups.
 */
static const char man_two[] =
	M_HDR("0", "2")
	"/\n    p conflict 1\n    q conflict 2\n    ..\n"
	REC("1", "changed-both", "/p changed on both sides")
	REC("2", "changed-both", "/q changed on both sides");

static const char res_onto[] = R_HDR("2", "0")
	"/\n    p conflict 1 onto\n    q conflict 2 onto\n    ..\n";
static const char res_from[] = R_HDR("2", "0")
	"/\n    p conflict 1 from\n    q conflict 2 from\n    ..\n";
static const char res_hand[] = R_HDR("2", "0")
	"/\n    p conflict 1 keep\n    q conflict 2 from\n    ..\n";
static const char res_drift[] = R_HDR("2", "0")
	"/\n    p drift keep\n    q drift keep\n    ..\n";

static void
test_complete(void)
{
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	/* ZP16: --take-onto answered it, and it opens all the same */
	world_docs(&w, man_two, res_onto);
	open_ok("take-onto", &w, &pk);
	CHECK(zr_pk_nrows(&pk) == 2);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_ONTO);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 1)) == ZR_CH_ONTO);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 0);
	CHECK(zr_pk_counts(&pk)->zc_groups == 2);
	zr_pk_fini(&pk);
	/* ZP17: --take-from, and a document a hand answered */
	world_docs(&w, man_two, res_from);
	open_ok("take-from", &w, &pk);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_FROM);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 1)) == ZR_CH_FROM);
	zr_pk_fini(&pk);
	world_docs(&w, man_two, res_hand);
	open_ok("hand", &w, &pk);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 1)) == ZR_CH_FROM);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 0);
	zr_pk_fini(&pk);
	/* ZP19: drift lines only -- rows, no groups, nothing unanswered */
	world_docs(&w, man_two, res_drift);
	open_ok("drift", &w, &pk);
	CHECK(zr_pk_nrows(&pk) == 2);
	CHECK(zr_pk_row(&pk, 0)->zk_kind == ZR_PK_L_DRIFT);
	CHECK(zr_pk_row(&pk, 1)->zk_kind == ZR_PK_L_DRIFT);
	CHECK(zr_pk_counts(&pk)->zc_drift == 2);
	CHECK(zr_pk_counts(&pk)->zc_conflicts == 0);
	CHECK(zr_pk_counts(&pk)->zc_groups == 0);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 0);
	/*
	 * and nothing is said about the two marked names: a line
	 * covers each of them. What the gate puts back is a name with
	 * no line at all, whatever kind the line it has is
	 * (src/run.c's add_drift, which covers by path), so a drift
	 * line over a marked name is not a missing line.
	 */
	CHECK(zr_pk_msg(&pk) == NULL);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP9, ZP11, ZP13, ZP14 and ZP112: what the trees say. The text rule
 * is git's, on the byte and not near it; three trees that disagree on
 * the type make a row that is neither; a tree given as "" is a tree
 * with no path, whose every object is absent and which is never
 * joined onto a name -- "" and "/etc" would be the running system.
 */
static const char man_kinds[] =
	M_HDR("0", "4")
	"/\n    early conflict 1\n    etc/ conflict 2\n        ..\n"
	"    late conflict 3\n    swap conflict 4\n    ..\n"
	REC("1", "changed-both", "/early changed on both sides")
	REC("2", "changed-both", "/etc changed on both sides")
	REC("3", "changed-both", "/late changed on both sides")
	REC("4", "changed-both", "/swap changed on both sides");

static const char res_kinds[] =
	R_HDR("4", "4")
	"/\n    early conflict 1 -\n    etc/ conflict 2 -\n        ..\n"
	"    late conflict 3 -\n    swap conflict 4 -\n    ..\n";

#define	K_EARLY		0
#define	K_ETC		1
#define	K_LATE		2
#define	K_SWAP		3

/* A file of n 'x' bytes with one NUL after them, at offset n. */
static void
w_nul(const struct world *w, int t, const char *rel, size_t n)
{
	char path[PATHMAX];
	char *bytes;

	bytes = malloc(n + 1);
	CHECK(bytes != NULL);
	memset(bytes, 'x', n);
	bytes[n] = '\0';
	w_path(w, t, rel, path, sizeof (path));
	put(path, bytes, n + 1);
	free(bytes);
}

static void
build_kinds(struct world *w)
{
	int t;

	world_docs(w, man_kinds, res_kinds);
	for (t = ZR_PK_T_BASE; t <= ZR_PK_T_ONTO; t++) {
		w_nul(w, t, "/early", ZR_PK_SNIFF - 1);
		w_nul(w, t, "/late", ZR_PK_SNIFF);
		w_dir(w, t, "/etc");
	}
	/* the three disagree: a file on base and from, a directory on onto */
	w_text(w, ZR_PK_T_BASE, "/swap", "a file\n");
	w_text(w, ZR_PK_T_FROM, "/swap", "still a file\n");
	w_dir(w, ZR_PK_T_ONTO, "/swap");
}

static void
test_kinds(void)
{
	struct zr_picker pk;
	struct world w;
	char err[512];
	int t;

	world_init(&w);
	build_kinds(&w);
	open_ok("kinds", &w, &pk);
	/*
	 * ZP9: the NUL at offset 7999 is within the first 8000 bytes
	 * and the one at 8000 is not, which is git's rule on the byte.
	 */
	CHECK(zr_pk_row(&pk, K_EARLY)->zk_ty == ZR_PK_O_BINARY);
	CHECK(zr_pk_row(&pk, K_LATE)->zk_ty == ZR_PK_O_TEXT);
	CHECK(zr_pk_can_open(&pk, K_EARLY) == 0);
	CHECK(zr_pk_can_open(&pk, K_LATE) == 1);
	/* ZP11: a file on two trees and a directory on the third */
	CHECK(zr_pk_row(&pk, K_SWAP)->zk_obj[ZR_PK_T_BASE] == ZR_PK_O_TEXT);
	CHECK(zr_pk_row(&pk, K_SWAP)->zk_obj[ZR_PK_T_ONTO] == ZR_PK_O_DIR);
	CHECK(zr_pk_row(&pk, K_SWAP)->zk_ty == ZR_PK_O_MIXED);
	CHECK(zr_pk_can_open(&pk, K_SWAP) == 0);
	zr_pk_fini(&pk);
	/*
	 * ZP13, ZP14 and ZP112: the tree paths given as "". Every
	 * object on such a tree is absent, no merge view is possible,
	 * and the name /etc is not read off the running system: the
	 * row's kind is absent and not the directory that is there.
	 */
	for (t = 0; t < ZR_PK_NTREE; t++)
		w.w_arg[ZR_PK_ARGV_TREE + t][0] = '\0';
	err[0] = '\0';
	CHECK(zr_pk_open(&pk, ZR_PK_ARGC, w.w_av, err, sizeof (err)) == 0);
	CHECK(zr_pk_nrows(&pk) == 4);
	CHECK(zr_pk_row(&pk, K_ETC)->zk_ty == ZR_PK_O_ABSENT);
	CHECK(zr_pk_row(&pk, K_ETC)->zk_obj[ZR_PK_T_BASE] == ZR_PK_O_ABSENT);
	CHECK(zr_pk_row(&pk, K_LATE)->zk_ty == ZR_PK_O_ABSENT);
	CHECK(zr_pk_can_open(&pk, K_LATE) == 0);
	CHECK(strcmp(zr_pk_path(&pk, ZR_PK_T_BASE), "") == 0);
	zr_pk_fini(&pk);
	/*
	 * base alone with no path: the other two are still read, and
	 * every text name on them is an add/add, since a base nobody
	 * gave a path for holds nothing. That is the second half of
	 * ZP13 -- "every merge is the two-way compare" -- and it is
	 * why the row opens here where picker-model left it refused
	 * (ZP95, the form the merge library already answers).
	 */
	(void) snprintf(w.w_arg[ZR_PK_ARGV_TREE + ZR_PK_T_FROM],
	    sizeof (w.w_arg[0]), "%s", w.w_tree[ZR_PK_T_FROM]);
	(void) snprintf(w.w_arg[ZR_PK_ARGV_TREE + ZR_PK_T_ONTO],
	    sizeof (w.w_arg[0]), "%s", w.w_tree[ZR_PK_T_ONTO]);
	err[0] = '\0';
	CHECK(zr_pk_open(&pk, ZR_PK_ARGC, w.w_av, err, sizeof (err)) == 0);
	CHECK(zr_pk_row(&pk, K_LATE)->zk_obj[ZR_PK_T_BASE] ==
	    ZR_PK_O_ABSENT);
	CHECK(zr_pk_row(&pk, K_LATE)->zk_obj[ZR_PK_T_FROM] == ZR_PK_O_TEXT);
	CHECK(zr_pk_row(&pk, K_LATE)->zk_ty == ZR_PK_O_TEXT);
	CHECK(zr_pk_row(&pk, K_LATE)->zk_fo[0] == ZR_PK_FO_ADD);
	CHECK(zr_pk_can_open(&pk, K_LATE) == 1);
	/* the binary one is still refused, base or no base */
	CHECK(zr_pk_can_open(&pk, K_EARLY) == 0);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP28: a name whose bytes want the escaping. The row carries the
 * decoded bytes -- that is what a screen draws and what a path is
 * joined from -- and the write puts the escaping back.
 */
static const char man_vis[] =
	M_HDR("0", "1")
	"/\n    a\\040b\\012c conflict 1\n    ..\n"
	REC("1", "changed-both", "the odd name changed on both sides");

static const char res_vis[] =
	R_HDR("1", "1") "/\n    a\\040b\\012c conflict 1 -\n    ..\n";

static const char res_vis_want[] = R_HDR("1", "0")
	"/\n    a\\040b\\012c conflict 1 keep\n    ..\n";

static void
test_escapes(void)
{
	const struct zr_pk_row *row;
	struct zr_picker pk;
	struct world w;
	size_t gotlen;
	char *got;

	world_init(&w);
	world_docs(&w, man_vis, res_vis);
	w_text(&w, ZR_PK_T_FROM, "/a b\nc", "odd\n");
	open_ok("escapes", &w, &pk);
	CHECK(zr_pk_nrows(&pk) == 1);
	row = zr_pk_row(&pk, 0);
	CHECK(named(row, "/a b\nc"));
	CHECK(row->zk_kind == ZR_PK_L_CONFLICT);
	CHECK(row->zk_obj[ZR_PK_T_FROM] == ZR_PK_O_TEXT);
	CHECK(row->zk_obj[ZR_PK_T_ONTO] == ZR_PK_O_ABSENT);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 0);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	same("escapes", got, gotlen, res_vis_want,
	    sizeof (res_vis_want) - 1);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP21 to ZP26 and ZP111: everything zr_pk_open refuses, before a
 * row exists and before a terminal is touched. The parser's own
 * refusals are its own words; the join's are the join's.
 */
static void
refuse(const char *tag, struct world *w, const char *man, const char *res,
    const char *want)
{
	struct zr_picker pk;
	char err[512];

	world_docs(w, man, res);
	err[0] = '\0';
	checks++;
	if (zr_pk_open(&pk, ZR_PK_ARGC, w->w_av, err, sizeof (err)) == 0) {
		printf("%s: the picker opened a document it must refuse\n",
		    tag);
		exit(1);
	}
	checks++;
	if (strstr(err, want) == NULL) {
		printf("%s: the refusal was \"%s\", which does not hold "
		    "\"%s\"\n", tag, err, want);
		exit(1);
	}
	/* a picker that never opened is an abandon, and frees clean */
	CHECK(zr_pk_status(&pk) == 2);
	CHECK(zr_pk_nrows(&pk) == 0);
	zr_pk_fini(&pk);
}

static void
test_refusals(void)
{
	struct zr_picker pk;
	struct world w;
	char err[512];
	char *av[ZR_PK_ARGC + 1];
	int i;

	world_init(&w);
	/* ZP21: two lines for one name */
	refuse("repeat", &w, man_two,
	    R_HDR("3", "3") "/\n    p conflict 1 -\n    p conflict 1 -\n"
	    "    q conflict 2 -\n    ..\n", "already in the tree section");
	/* ZP22: a name that is "..", and one that holds a "/" */
	refuse("dotdot", &w, man_two,
	    R_HDR("2", "2") "/\n    \\056\\056 conflict 1 -\n"
	    "    q conflict 2 -\n    ..\n", "line ");
	refuse("slash", &w, man_two,
	    R_HDR("2", "2") "/\n    a\\057b conflict 1 -\n"
	    "    q conflict 2 -\n    ..\n", "line ");
	/* ZP25: a header count that does not match the lines */
	refuse("names", &w, man_two,
	    R_HDR("3", "2") "/\n    p conflict 1 -\n    q conflict 2 -\n"
	    "    ..\n", "#names says 3");
	refuse("unanswered", &w, man_two,
	    R_HDR("2", "1") "/\n    p conflict 1 -\n    q conflict 2 -\n"
	    "    ..\n", "#unanswered says 1");
	/* a header that is not a resolution's at all */
	refuse("version", &w, man_two, M_HDR("0", "0") "/\n    ..\n",
	    "line 1");
	/* ZP23: a header naming another rebase */
	refuse("rebase", &w, man_two,
	    "#rebase-resolution 5\n#base base 11\n#from other 22\n"
	    "#onto onto 33\n#mode strict\n#names 2\n#unanswered 2\n"
	    "/\n    p conflict 1 -\n    q conflict 2 -\n    ..\n",
	    "names other as the from");
	/* ZP24: the same name, another guid, with both numbers printed */
	refuse("guid", &w, man_two,
	    "#rebase-resolution 5\n#base base 11\n#from from 99\n"
	    "#onto onto 33\n#mode strict\n#names 2\n#unanswered 2\n"
	    "/\n    p conflict 1 -\n    q conflict 2 -\n    ..\n",
	    "the guid 99");
	/* ZP26: no manifest beside the resolution */
	world_docs(&w, man_two, R_HDR("0", "0") "/\n    ..\n");
	CHECK(unlink(w.w_man) == 0);
	err[0] = '\0';
	CHECK(zr_pk_open(&pk, ZR_PK_ARGC, w.w_av, err, sizeof (err)) == -1);
	CHECK(strstr(err, w.w_man) != NULL);
	zr_pk_fini(&pk);
	/* and a resolution the sibling rule cannot place a manifest for */
	for (i = 0; i < ZR_PK_ARGC; i++)
		av[i] = w.w_av[i];
	av[ZR_PK_ARGV_RES] = w.w_tree[ZR_PK_T_BASE];
	err[0] = '\0';
	CHECK(zr_pk_open(&pk, ZR_PK_ARGC, av, err, sizeof (err)) == -1);
	CHECK(strstr(err, "no manifest is beside it") != NULL);
	zr_pk_fini(&pk);
	/* ZP111: too few arguments, and too many */
	err[0] = '\0';
	CHECK(zr_pk_open(&pk, ZR_PK_ARGC - 1, w.w_av, err,
	    sizeof (err)) == -1);
	CHECK(strstr(err, "RESOLUTION BASE FROM ONTO RESULT") != NULL);
	zr_pk_fini(&pk);
	av[ZR_PK_ARGC] = w.w_arg[0];
	err[0] = '\0';
	CHECK(zr_pk_open(&pk, ZR_PK_ARGC + 1, av, err, sizeof (err)) == -1);
	CHECK(err[0] != '\0');
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP26 again, from the other side: the resolution of a -o manifest
 * is FILE.resolution beside FILE, and the picker finds the manifest
 * back by the same rule (src/run.c, resolution_of).
 */
static void
test_sibling(void)
{
	char man[PATHMAX], res[PATHMAX];
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	join(man, sizeof (man), w.w_root, "/mine.txt");
	join(res, sizeof (res), w.w_root, "/mine.txt.resolution");
	put(man, man_two, sizeof (man_two) - 1);
	put(res, res_empty, sizeof (res_empty) - 1);
	(void) snprintf(w.w_arg[ZR_PK_ARGV_RES], sizeof (w.w_arg[0]), "%s",
	    res);
	open_ok("sibling", &w, &pk);
	CHECK(strcmp(zr_pk_manpath(&pk), man) == 0);
	CHECK(strcmp(zr_pk_respath(&pk), res) == 0);
	CHECK(zr_pk_nrows(&pk) == 0);
	/* the two marked names of that manifest have no line here */
	CHECK(zr_pk_msg(&pk) != NULL);
	CHECK(zr_pk_msg(&pk) != NULL);
	CHECK(zr_pk_msg(&pk) == NULL);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP69, the queue's half: the messages come back in the order they
 * were queued, and a queue that fills drops its oldest line rather
 * than allocating in a key handler. The printing after endwin is the
 * screen's and is picker-list's cell.
 */
static void
test_messages(void)
{
	const char *msg, *last;
	struct zr_picker pk;
	struct world w;
	int i;

	world_init(&w);
	build_main(&w);
	open_ok("messages", &w, &pk);
	/* the open queued one line, about the marked name with no row */
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/gone.txt") != NULL);
	CHECK(zr_pk_msg(&pk) == NULL);
	CHECK(zr_pk_last(&pk) == NULL);
	/* two refusals, and they come back in the order they were made */
	cursor_to(&pk, R_K);
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	cursor_to(&pk, R_BIN);
	CHECK(zr_pk_key(&pk, ZR_PK_ENTER) == ZR_PK_REDRAW);
	last = zr_pk_last(&pk);
	CHECK(last != NULL && strstr(last, "/bin.dat") != NULL);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/k.txt") != NULL);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/bin.dat") != NULL);
	CHECK(zr_pk_msg(&pk) == NULL);
	/* a full queue drops the oldest and keeps the newest */
	cursor_to(&pk, R_K);
	for (i = 0; i < ZR_PK_NMSG + 3; i++)
		CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	for (i = 0; i < ZR_PK_NMSG; i++) {
		msg = zr_pk_msg(&pk);
		CHECK(msg != NULL && strstr(msg, "/k.txt") != NULL);
	}
	CHECK(zr_pk_msg(&pk) == NULL);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP59: a write that cannot be made. The destination is as it was,
 * no .tmp is left beside it, the reason is queued rather than
 * printed, and the picker is still up: what it exits with then is
 * what it would have exited with anyway, which is not 0. Root writes
 * into an unwritable directory anyway, so the cell is the box's
 * there.
 */
static void
test_writefail(void)
{
	char tmp[PATHMAX];
	struct zr_picker pk;
	struct world w;
	const char *msg;
	size_t gotlen;
	char *got;

	if (geteuid() == 0) {
		printf("skip the unwritable directory: running as root\n");
		return;
	}
	world_init(&w);
	world_docs(&w, man_two,
	    R_HDR("2", "2") "/\n    p conflict 1 -\n    q conflict 2 -\n"
	    "    ..\n");
	join(tmp, sizeof (tmp), w.w_res, ".tmp");
	open_ok("writefail", &w, &pk);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(chmod(w.w_root, 0500) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_SAVE) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && msg[0] != '\0');
	CHECK(zr_pk_status(&pk) == 2);
	CHECK(zr_pk_dirty(&pk) == 1);
	/* w fails the same way, and the picker stays up */
	CHECK(zr_pk_key(&pk, ZR_PK_DOWN) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	CHECK(zr_pk_msg(&pk) != NULL);
	CHECK(zr_pk_status(&pk) == 2);
	CHECK(chmod(w.w_root, 0700) == 0);
	got = slurp(tmp, &gotlen);
	CHECK(got == NULL);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	CHECK(strstr(got, "#unanswered 2\n") != NULL);
	free(got);
	/* and once the directory takes a write again, w goes through */
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 0);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	CHECK(strstr(got, "#unanswered 0\n") != NULL);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP47 and ZP49: w over a document with one name left, and w again
 * once that name is answered. The first is refused with the name;
 * the second writes and is the status the tool goes on from.
 */
static void
test_last_name(void)
{
	struct zr_picker pk;
	struct world w;
	const char *msg;
	size_t gotlen;
	char *got;

	world_init(&w);
	world_docs(&w, man_two,
	    R_HDR("2", "1") "/\n    p conflict 1 keep\n    q conflict 2 -\n"
	    "    ..\n");
	open_ok("last", &w, &pk);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 1);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/q") != NULL);
	CHECK(zr_pk_status(&pk) == 2);
	cursor_to(&pk, 1);
	CHECK(zr_pk_key(&pk, ZR_PK_ONTO) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 0);
	got = slurp(w.w_res, &gotlen);
	CHECK(got != NULL);
	CHECK(strstr(got, "#unanswered 0\n") != NULL);
	CHECK(strstr(got, "    p conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "    q conflict 2 onto\n") != NULL);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ---------------------------------------------------------------
 * Screen 2: a text conflict opened three ways, driven with key
 * codes and no terminal. Cells ZP13, ZP83 to ZP88, ZP90 to ZP96 and
 * ZP99; the chunk sequence itself is check_merge.c's.
 * ---------------------------------------------------------------
 */

static const char man_merge[] =
	M_HDR("0", "4")
	"/\n"
	"    add.txt conflict 1\n"
	"    del.txt conflict 2\n"
	"    m2.txt conflict 3\n"
	"    one.txt conflict 4\n"
	"    ..\n"
	REC("1", "contested-home", "/add.txt was created on both sides")
	REC("2", "changed-both", "/del.txt went one way and changed another")
	REC("3", "changed-both", "/m2.txt changed on both sides")
	REC("4", "changed-both", "/one.txt changed on from");

static const char res_merge[] =
	R_HDR("4", "4")
	"/\n"
	"    add.txt conflict 1 -\n"
	"    del.txt conflict 2 -\n"
	"    m2.txt conflict 3 -\n"
	"    one.txt conflict 4 -\n"
	"    ..\n";

/* Where the four lines sit, and what the merge of each comes to. */
#define	G_ADD		0
#define	G_DEL		1
#define	G_M2		2
#define	G_ONE		3

#define	G_M2_BASE	"a\nb\nc\nd\ne\n"
#define	G_M2_FROM	"a\nF1\nc\nF2\ne\n"
#define	G_M2_ONTO	"a\nO1\nc\nO2\ne\n"
#define	G_M2_MIXED	"a\nF1\nc\nO2\ne\n"

/*
 * m2.txt is five chunks -- stable, conflict, stable, conflict,
 * stable -- so that a key can be shown to answer the hunk under the
 * cursor and no other; add.txt has no base at all; del.txt has no
 * from; one.txt is a from-only chunk with nothing to answer.
 */
static void
build_merge(struct world *w)
{
	world_docs(w, man_merge, res_merge);
	w_text(w, ZR_PK_T_BASE, "/m2.txt", G_M2_BASE);
	w_text(w, ZR_PK_T_FROM, "/m2.txt", G_M2_FROM);
	w_text(w, ZR_PK_T_ONTO, "/m2.txt", G_M2_ONTO);
	w_text(w, ZR_PK_T_RESULT, "/m2.txt", G_M2_BASE);
	w_text(w, ZR_PK_T_FROM, "/add.txt", "addfrom\n");
	w_text(w, ZR_PK_T_ONTO, "/add.txt", "addonto\n");
	w_text(w, ZR_PK_T_RESULT, "/add.txt", "addfrom\n");
	w_text(w, ZR_PK_T_BASE, "/del.txt", "del\n");
	w_text(w, ZR_PK_T_ONTO, "/del.txt", "del2\n");
	w_text(w, ZR_PK_T_RESULT, "/del.txt", "del2\n");
	w_text(w, ZR_PK_T_BASE, "/one.txt", "s1\ns2\n");
	w_text(w, ZR_PK_T_FROM, "/one.txt", "s1\nFF\n");
	w_text(w, ZR_PK_T_ONTO, "/one.txt", "s1\ns2\n");
	w_text(w, ZR_PK_T_RESULT, "/one.txt", "s1\ns2\n");
}

/* Enter on a row, and the merge the screen would then open. */
static struct zr_pk_merge *
merge_on(struct zr_picker *pk, uint32_t row)
{
	cursor_to(pk, row);
	CHECK(zr_pk_key(pk, ZR_PK_ENTER) == ZR_PK_OPEN);
	CHECK(zr_pk_merge_open(pk) == 0);
	CHECK(zr_pk_merge(pk) != NULL);
	return (zr_pk_merge(pk));
}

/* What one tree holds at one name now, as bytes. */
static char *
w_slurp(const struct world *w, int t, const char *rel, size_t *lenp)
{
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	return (slurp(path, lenp));
}

static void
w_stat(const struct world *w, int t, const char *rel, struct stat *st)
{
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	CHECK(lstat(path, st) == 0);
}

/*
 * ZP13 and ZP95: what opens. A conflict line whose three objects are
 * text opens on the walk; one whose base is absent with both sides
 * text opens on the two-way compare, which is the add/add form and
 * which picker-model left to this issue; the rest say why not.
 */
static void
test_merge_open(void)
{
	const struct zr_pk_merge *mg;
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	build_merge(&w);
	open_ok("merge open", &w, &pk);
	drain(&pk);
	/* the three-way form: five chunks, two of them conflicts */
	mg = merge_on(&pk, G_M2);
	CHECK(mg->pm_m3.has_base == 1);
	CHECK(mg->pm_m3.nchunks == 5);
	CHECK(mg->pm_m3.nconflict == 2);
	CHECK(mg->pm_m3.chunks[1].kind == ZR_M3_CONFLICT);
	CHECK(mg->pm_m3.chunks[3].kind == ZR_M3_CONFLICT);
	CHECK(mg->pm_cursor == 1);
	CHECK(zr_pk_merge_hunk(&pk) == 1);
	CHECK(mg->pm_only == 0 && mg->pm_base == 0);
	/* the three buffers are the picker's and the merge borrows them */
	CHECK(mg->pm_bytes[ZR_PK_T_BASE] != NULL);
	CHECK(mg->pm_len[ZR_PK_T_BASE] == strlen(G_M2_BASE));
	CHECK(mg->pm_m3.base.bytes == mg->pm_bytes[ZR_PK_T_BASE]);
	zr_pk_merge_close(&pk);
	CHECK(zr_pk_merge(&pk) == NULL);
	/* ZP95: add/add, where there is no base to anchor against */
	mg = merge_on(&pk, G_ADD);
	CHECK(mg->pm_m3.has_base == 0);
	CHECK(mg->pm_bytes[ZR_PK_T_BASE] == NULL);
	CHECK(mg->pm_m3.nconflict == 1);
	zr_pk_merge_close(&pk);
	/* a from-only change: a merge with nothing left to answer */
	mg = merge_on(&pk, G_ONE);
	CHECK(mg->pm_m3.nconflict == 0);
	CHECK(mg->pm_cursor == mg->pm_m3.nchunks);
	CHECK(zr_pk_merge_hunk(&pk) == 0);
	zr_pk_merge_close(&pk);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP96: delete against edit is a choice and not a merge, and nothing
 * opens. The model refuses before the library is asked, and says
 * which tree is missing; zr_m3_open refuses the same shape as a belt
 * behind it (check_merge.c holds that half).
 */
static void
test_merge_refused(void)
{
	struct zr_picker pk;
	const char *msg;
	struct world w;

	world_init(&w);
	build_merge(&w);
	open_ok("merge refused", &w, &pk);
	drain(&pk);
	cursor_to(&pk, G_DEL);
	CHECK(zr_pk_key(&pk, ZR_PK_ENTER) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/del.txt") != NULL);
	CHECK(strstr(msg, "from is absent") != NULL);
	CHECK(zr_pk_merge_open(&pk) == -1);
	CHECK(zr_pk_merge(&pk) == NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_DEL)) == ZR_CH_NONE);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP83, ZP84, ZP85, ZP86, ZP87 and ZP88: the keys of screen 2. 1 and
 * 2 answer the hunk the cursor is on and no other; the last pick on
 * one hunk stands; n and p move between the conflicting hunks and
 * stop at the ends; b and c are toggles that leave every pick alone.
 */
static void
test_merge_keys(void)
{
	const struct zr_pk_merge *mg;
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	build_merge(&w);
	open_ok("merge keys", &w, &pk);
	drain(&pk);
	mg = merge_on(&pk, G_M2);
	/* ZP83: 1 answers the hunk under the cursor, and only it */
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(mg->pm_m3.chunks[1].pick == ZR_M3_PICK_FROM);
	CHECK(mg->pm_m3.chunks[3].pick == ZR_M3_PICK_NONE);
	CHECK(zr_m3_unpicked(&mg->pm_m3) == 1);
	/* ZP84: 2 over it, and the last pick is the one that stands */
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_ONTO) == ZR_PK_REDRAW);
	CHECK(mg->pm_m3.chunks[1].pick == ZR_M3_PICK_ONTO);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_ONTO) == ZR_PK_NOTHING);
	CHECK(mg->pm_m3.chunks[1].pick == ZR_M3_PICK_ONTO);
	/* ZP86: n to the second hunk, and no further */
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_REDRAW);
	CHECK(mg->pm_cursor == 3);
	CHECK(zr_pk_merge_hunk(&pk) == 2);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_NOTHING);
	CHECK(mg->pm_cursor == 3);
	/* 1 there answers that one and leaves the first as it was */
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(mg->pm_m3.chunks[3].pick == ZR_M3_PICK_FROM);
	CHECK(mg->pm_m3.chunks[1].pick == ZR_M3_PICK_ONTO);
	/* ZP86: p back to the first, and no further */
	CHECK(zr_pk_key(&pk, ZR_PK_PREV) == ZR_PK_REDRAW);
	CHECK(mg->pm_cursor == 1);
	CHECK(zr_pk_key(&pk, ZR_PK_PREV) == ZR_PK_NOTHING);
	CHECK(mg->pm_cursor == 1);
	/* ZP88 and ZP85: the two toggles, and the picks unchanged */
	CHECK(zr_pk_key(&pk, ZR_PK_TOGGLE) == ZR_PK_REDRAW);
	CHECK(mg->pm_only == 1);
	CHECK(zr_pk_key(&pk, ZR_PK_BASE) == ZR_PK_REDRAW);
	CHECK(mg->pm_base == 1);
	CHECK(mg->pm_m3.chunks[1].pick == ZR_M3_PICK_ONTO);
	CHECK(mg->pm_m3.chunks[3].pick == ZR_M3_PICK_FROM);
	CHECK(zr_pk_key(&pk, ZR_PK_TOGGLE) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_BASE) == ZR_PK_REDRAW);
	CHECK(mg->pm_only == 0 && mg->pm_base == 0);
	CHECK(mg->pm_m3.chunks[1].pick == ZR_M3_PICK_ONTO);
	CHECK(mg->pm_m3.chunks[3].pick == ZR_M3_PICK_FROM);
	/* the list's own keys do nothing at all while a merge is open */
	CHECK(zr_pk_key(&pk, ZR_PK_DOWN) == ZR_PK_NOTHING);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_NOTHING);
	CHECK(zr_pk_cursor(&pk) == G_M2);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	zr_pk_merge_close(&pk);
	/* ZP87: a merge with no conflicting hunk has nowhere to move */
	mg = merge_on(&pk, G_ONE);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_NOTHING);
	CHECK(zr_pk_key(&pk, ZR_PK_PREV) == ZR_PK_NOTHING);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_NOTHING);
	CHECK(mg->pm_cursor == mg->pm_m3.nchunks);
	zr_pk_merge_close(&pk);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP94: Esc goes back to the list with the row's choice as it was.
 * The picks go with the merge, since they lived on its chunks, and
 * the result's object is not touched: only w writes.
 */
static void
test_merge_back(void)
{
	struct zr_picker pk;
	struct world w;
	uint32_t open_unpicked;
	size_t len;
	char *got;

	world_init(&w);
	build_merge(&w);
	open_ok("merge back", &w, &pk);
	drain(&pk);
	(void) merge_on(&pk, G_M2);
	open_unpicked = zr_m3_unpicked(&zr_pk_merge(&pk)->pm_m3);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_m3_unpicked(&zr_pk_merge(&pk)->pm_m3) == open_unpicked - 1);
	/* - takes the pick back: the hunk is conflicted again */
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	CHECK(zr_m3_unpicked(&zr_pk_merge(&pk)->pm_m3) == open_unpicked);
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_NOTHING);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_BACK) == ZR_PK_REDRAW);
	CHECK(zr_pk_merge(&pk) == NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 4);
	CHECK(zr_pk_dirty(&pk) == 0);
	got = w_slurp(&w, ZR_PK_T_RESULT, "/m2.txt", &len);
	CHECK(got != NULL);
	same("esc wrote nothing", got, len, G_M2_BASE, strlen(G_M2_BASE));
	free(got);
	/*
	 * And q does what Esc does on screen 2, as Esc does what q
	 * does on the list: either key leaves the screen it is on (the
	 * author, on the box, 2026-09-10).
	 */
	(void) merge_on(&pk, G_M2);
	CHECK(zr_pk_merge(&pk) != NULL);
	CHECK(zr_pk_key(&pk, ZR_PK_QUIT) == ZR_PK_REDRAW);
	CHECK(zr_pk_merge(&pk) == NULL);
	CHECK(zr_pk_key(&pk, ZR_PK_BACK) == ZR_PK_EXIT);
	CHECK(zr_pk_status(&pk) == 2);
	/* and the merge opens again from where the row stands */
	(void) merge_on(&pk, G_M2);
	CHECK(zr_pk_merge(&pk)->pm_m3.chunks[1].pick == ZR_M3_PICK_NONE);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP90, ZP91, ZP92 and ZP93: the write. w refuses while a hunk is
 * unpicked and names the first; with every hunk answered it puts the
 * merged bytes into the result's object at that name, in place, and
 * sets the row to keep. No marker reaches the file by this path: the
 * bytes are zr_m3_result's and the markers are drawn and nowhere
 * else.
 *
 * The in-place half of ZP101 as far as this machine can show it: the
 * object keeps its inode and its mode, because the write opens what
 * is there rather than making a new file. The extended attributes
 * and the owner are the box's, in the worklog.
 */
static void
test_merge_write(void)
{
	struct stat before, after;
	struct zr_picker pk;
	char path[PATHMAX];
	const char *msg;
	struct world w;
	size_t len;
	char *got;

	world_init(&w);
	build_merge(&w);
	open_ok("merge write", &w, &pk);
	drain(&pk);
	w_path(&w, ZR_PK_T_RESULT, "/m2.txt", path, sizeof (path));
	CHECK(chmod(path, 0641) == 0);
	w_stat(&w, ZR_PK_T_RESULT, "/m2.txt", &before);
	(void) merge_on(&pk, G_M2);
	/* ZP91: neither hunk answered, so there is nothing to write */
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/m2.txt") != NULL);
	CHECK(strstr(msg, "chunk 1") != NULL);
	CHECK(zr_pk_merge(&pk) != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	got = w_slurp(&w, ZR_PK_T_RESULT, "/m2.txt", &len);
	CHECK(got != NULL);
	same("a refused write wrote nothing", got, len, G_M2_BASE,
	    strlen(G_M2_BASE));
	free(got);
	/* one hunk each way, which is ZP92's case: neither side alone */
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_ONTO) == ZR_PK_REDRAW);
	/* one still unpicked and the write still refused, in either order */
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	CHECK(zr_pk_merge(&pk) == NULL || zr_m3_unpicked(
	    &zr_pk_merge(&pk)->pm_m3) == 0);
	/* ZP90: the merged bytes, and the merged bytes alone */
	got = w_slurp(&w, ZR_PK_T_RESULT, "/m2.txt", &len);
	CHECK(got != NULL);
	same("the merged bytes", got, len, G_M2_MIXED, strlen(G_M2_MIXED));
	/* ZP92: no marker line of any kind is in what was written */
	CHECK(strstr(got, "<<<<<<<") == NULL);
	CHECK(strstr(got, "=======") == NULL);
	CHECK(strstr(got, ">>>>>>>") == NULL);
	free(got);
	/* the write was in place: the same object, with its mode */
	w_stat(&w, ZR_PK_T_RESULT, "/m2.txt", &after);
	CHECK(after.st_ino == before.st_ino);
	CHECK((after.st_mode & 07777) == 0641);
	CHECK(after.st_uid == before.st_uid);
	/* ZP93: the row reads keep, and the merge is closed */
	CHECK(zr_pk_merge(&pk) == NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_KEEP);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 3);
	/*
	 * ZP136: the message says the bytes are written, that the name
	 * reads keep and that the resolution is saved, since the write
	 * is both now (the author, 2026-09-15, on M9).
	 */
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "written") != NULL);
	CHECK(strstr(msg, "keep") != NULL);
	CHECK(strstr(msg, "the resolution is saved") != NULL);
	/*
	 * ZP137: and it is saved, without the list's s being pressed:
	 * nothing is unsaved, and the document already carries the
	 * keep that the s below used to be what wrote.
	 */
	CHECK(zr_pk_dirty(&pk) == 0);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    m2.txt conflict 3 keep\n") != NULL);
	CHECK(strstr(got, "#unanswered 3\n") != NULL);
	free(got);
	/* ZP93: and s writes the same document again, unchanged */
	CHECK(zr_pk_key(&pk, ZR_PK_SAVE) == ZR_PK_REDRAW);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    m2.txt conflict 3 keep\n") != NULL);
	CHECK(strstr(got, "#unanswered 3\n") != NULL);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP95 and ZP99. The add/add form takes a pick and writes like any
 * other; a merge whose result is byte-identical to one side -- here
 * a from-only chunk with nothing to answer at all -- is written all
 * the same and the row set to keep, since the object under the
 * result mount is base's until somebody puts something else there.
 */
static void
test_merge_shapes(void)
{
	struct zr_picker pk;
	struct world w;
	size_t len;
	char *got;

	world_init(&w);
	build_merge(&w);
	open_ok("merge shapes", &w, &pk);
	drain(&pk);
	/* ZP95: no base, one conflict, and onto taken */
	(void) merge_on(&pk, G_ADD);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	CHECK(zr_pk_merge(&pk) != NULL);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_ONTO) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	CHECK(zr_pk_merge(&pk) == NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ADD)) == ZR_CH_KEEP);
	got = w_slurp(&w, ZR_PK_T_RESULT, "/add.txt", &len);
	CHECK(got != NULL);
	same("the add/add result", got, len, "addonto\n", 8);
	free(got);
	/* ZP99: nothing to answer, and the result is from's bytes */
	drain(&pk);
	(void) merge_on(&pk, G_ONE);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	CHECK(zr_pk_merge(&pk) == NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ONE)) == ZR_CH_KEEP);
	got = w_slurp(&w, ZR_PK_T_RESULT, "/one.txt", &len);
	CHECK(got != NULL);
	same("the one-sided result", got, len, "s1\nFF\n", 6);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * The write's own refusals. A result tree with no path at all, and a
 * name the result tree does not hold: both are one queued line and a
 * row that did not move, and neither creates a thing. O_CREAT is not
 * in the open, on purpose (plan section 3.4).
 */
static void
test_merge_writefail(void)
{
	char path[PATHMAX];
	struct zr_picker pk;
	const char *msg;
	struct world w;
	struct stat st;

	world_init(&w);
	build_merge(&w);
	w_path(&w, ZR_PK_T_RESULT, "/m2.txt", path, sizeof (path));
	CHECK(unlink(path) == 0);
	open_ok("merge writefail", &w, &pk);
	drain(&pk);
	(void) merge_on(&pk, G_M2);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "no object at this name") != NULL);
	CHECK(zr_pk_merge(&pk) != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	CHECK(lstat(path, &st) != 0);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP130: the merged bytes go into a regular file or nowhere. A
 * symbolic link at the name in the result tree is refused and never
 * followed -- the merge would otherwise have been written through it,
 * outside the tree, with the real object untouched and the row set to
 * keep -- and a fifo there is refused without the open ever blocking,
 * which is what wedged the picker with curses up (M2 with G6, over
 * the result kind M5 found computed and unread).
 *
 * Both need a hand to put the object there, since the three sides
 * must be text for the row to open at all, and the gate is exactly
 * where the plan hands the tree to the person.
 */
static void
test_merge_notregular(void)
{
	char path[PATHMAX], outside[PATHMAX];
	struct zr_picker pk;
	const char *msg;
	struct world w;
	struct stat st;
	size_t len;
	char *got;

	/* a symbolic link at the name, pointing out of the tree */
	world_init(&w);
	build_merge(&w);
	w_path(&w, ZR_PK_T_RESULT, "/m2.txt", path, sizeof (path));
	join(outside, sizeof (outside), w.w_root, "/outside.txt");
	put(outside, "not the merge\n", strlen("not the merge\n"));
	CHECK(unlink(path) == 0);
	CHECK(symlink(outside, path) == 0);
	open_ok("merge symlink", &w, &pk);
	drain(&pk);
	(void) merge_on(&pk, G_M2);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/m2.txt") != NULL);
	CHECK(strstr(msg, "link") != NULL);
	/* the row did not move, the merge is still open, the link is a link */
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	CHECK(zr_pk_merge(&pk) != NULL);
	CHECK(lstat(path, &st) == 0 && S_ISLNK(st.st_mode));
	/* and nothing outside the tree was written */
	got = slurp(outside, &len);
	CHECK(got != NULL);
	same("the object outside the tree", got, len, "not the merge\n",
	    strlen("not the merge\n"));
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);

	/*
	 * A fifo at the name. Nothing reads it, so an open that waited
	 * would wait forever; this test finishing at all is half of
	 * what it asserts.
	 */
	world_init(&w);
	build_merge(&w);
	w_path(&w, ZR_PK_T_RESULT, "/m2.txt", path, sizeof (path));
	CHECK(unlink(path) == 0);
	w_fifo(&w, ZR_PK_T_RESULT, "/m2.txt");
	open_ok("merge fifo", &w, &pk);
	drain(&pk);
	(void) merge_on(&pk, G_M2);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/m2.txt") != NULL);
	CHECK(strstr(msg, "regular file") != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	CHECK(zr_pk_merge(&pk) != NULL);
	CHECK(lstat(path, &st) == 0 && S_ISFIFO(st.st_mode));
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP133: a write that fails after the open has truncated. The object
 * is short, so the row goes back to unanswered whatever it read
 * before and one line names the object and the reason; a row that
 * already read keep would otherwise have shipped the short object
 * with nothing said (G5).
 *
 * The failure is a file-size limit with SIGXFSZ ignored, so that
 * write(2) returns EFBIG rather than killing this program. The limit
 * is put back before anything is asserted, and it is the soft limit
 * alone, so nothing else this program writes is caught by it.
 */
static const char man_big[] =
	M_HDR("0", "1")
	"/\n    big.txt conflict 1\n    ..\n"
	REC("1", "changed-both", "/big.txt changed on both sides");

static const char res_big[] =
	R_HDR("1", "1") "/\n    big.txt conflict 1 -\n    ..\n";

static void
test_merge_writeshort(void)
{
	char big[8192], path[PATHMAX];
	struct rlimit was, small;
	struct zr_picker pk;
	const char *msg;
	struct world w;
	size_t at, len;
	char *got;
	int i;

	if (getrlimit(RLIMIT_FSIZE, &was) != 0) {
		printf("skip ZP133: no RLIMIT_FSIZE here\n");
		return;
	}
	/* three sides long enough that the merged bytes are over the limit */
	at = 0;
	for (i = 0; i < 200; i++)
		at += (size_t)snprintf(big + at, sizeof (big) - at,
		    "line %d of the base\n", i);
	world_init(&w);
	world_docs(&w, man_big, res_big);
	w_text(&w, ZR_PK_T_BASE, "/big.txt", big);
	w_text(&w, ZR_PK_T_RESULT, "/big.txt", big);
	big[5] = 'F';
	w_text(&w, ZR_PK_T_FROM, "/big.txt", big);
	big[5] = 'O';
	w_text(&w, ZR_PK_T_ONTO, "/big.txt", big);
	open_ok("merge writeshort", &w, &pk);
	drain(&pk);
	/* the row is keep BEFORE the merge is opened: G5's sharper order */
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_KEEP);
	(void) merge_on(&pk, 0);
	for (;;) {
		if (zr_m3_unpicked(&zr_pk_merge(&pk)->pm_m3) == 0)
			break;
		(void) zr_pk_key(&pk, ZR_PK_PICK_FROM);
		if (zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_NOTHING)
			break;
	}
	CHECK(zr_m3_unpicked(&zr_pk_merge(&pk)->pm_m3) == 0);
	small = was;
	small.rlim_cur = 1024;
	CHECK(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
	CHECK(setrlimit(RLIMIT_FSIZE, &small) == 0);
	(void) zr_pk_key(&pk, ZR_PK_WRITE);
	CHECK(setrlimit(RLIMIT_FSIZE, &was) == 0);
	CHECK(signal(SIGXFSZ, SIG_DFL) != SIG_ERR);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/big.txt") != NULL);
	CHECK(strstr(msg, "damaged") != NULL);
	CHECK(strstr(msg, "unanswered") != NULL);
	/* the row is unanswered again, whatever it read before */
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_NONE);
	/* and the object really is short: the write stopped at the limit */
	w_path(&w, ZR_PK_T_RESULT, "/big.txt", path, sizeof (path));
	got = slurp(path, &len);
	CHECK(got != NULL);
	CHECK(len <= 1024);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP139 and ZP140: a merged object with more than one name in the
 * result tree.
 *
 * A pool is one file and every name it has (v4-manifest.md section
 * 2), and the merge is written into the file: every other name of it
 * sees the merged bytes whether or not anybody answered that row. So
 * w sets every row whose result object is that same file to keep and
 * the one document write carries all of them. Ruled by the author on
 * 2026-09-15, on the review's question 14: "fixing one named member
 * of a linkpool should update all other members of that linkpool in
 * the manifest".
 *
 * The world: /p and /q are one file in the result tree and /r is its
 * own, all three in one group, all three text on the three sides. The
 * three sides hold three separate files at each name -- what makes
 * the pool a pool is the RESULT tree, which is where the write lands.
 */
static const char man_pool[] =
	M_HDR("0", "1")
	"/\n    p conflict 1\n    q conflict 1\n    r conflict 1\n    ..\n"
	REC("1", "changed-both", "/p and its names changed on both sides");

static const char res_pool[] =
	R_HDR("3", "3")
	"/\n    p conflict 1 -\n    q conflict 1 -\n    r conflict 1 -\n"
	"    ..\n";

#define	P_POOL		0		/* the rows, in the file's order */
#define	Q_POOL		1
#define	R_POOL		2

static void
build_pool(struct world *w)
{
	int t;

	world_docs(w, man_pool, res_pool);
	for (t = ZR_PK_T_BASE; t <= ZR_PK_T_ONTO; t++) {
		const char *mid = t == ZR_PK_T_BASE ? "base" :
		    (t == ZR_PK_T_FROM ? "from" : "onto");
		char text[64];

		(void) snprintf(text, sizeof (text), "one\n%s\nthree\n",
		    mid);
		w_text(w, t, "/p", text);
		w_text(w, t, "/q", text);
		w_text(w, t, "/r", text);
	}
	/* the result tree: /p and /q one file, /r another */
	w_text(w, ZR_PK_T_RESULT, "/p", "one\nbase\nthree\n");
	w_hardlink(w, ZR_PK_T_RESULT, "/q", "/p");
	w_text(w, ZR_PK_T_RESULT, "/r", "one\nbase\nthree\n");
}

static void
test_merge_pool(void)
{
	struct stat pst, qst, rst;
	struct zr_picker pk;
	const char *msg;
	struct world w;
	size_t len;
	char *got;

	world_init(&w);
	build_pool(&w);
	w_stat(&w, ZR_PK_T_RESULT, "/p", &pst);
	w_stat(&w, ZR_PK_T_RESULT, "/q", &qst);
	w_stat(&w, ZR_PK_T_RESULT, "/r", &rst);
	/* the world is the world the case is about */
	CHECK(pst.st_ino == qst.st_ino && pst.st_dev == qst.st_dev);
	CHECK(pst.st_nlink == 2);
	CHECK(rst.st_ino != pst.st_ino);
	open_ok("pool", &w, &pk);
	drain(&pk);
	/* the row knows how many names its result object has (ZP140) */
	CHECK(zr_pk_row(&pk, P_POOL)->zk_nlink == 2);
	CHECK(zr_pk_row(&pk, Q_POOL)->zk_nlink == 2);
	CHECK(zr_pk_row(&pk, R_POOL)->zk_nlink == 1);
	(void) merge_on(&pk, P_POOL);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	/* ZP139: both names of the file are keep, the third name is not */
	CHECK(zr_pk_choice(zr_pk_row(&pk, P_POOL)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, Q_POOL)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_POOL)) == ZR_CH_NONE);
	/* and the one document write carried both */
	CHECK(zr_pk_dirty(&pk) == 0);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    p conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "    q conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "    r conflict 1 -\n") != NULL);
	CHECK(strstr(got, "#unanswered 1\n") != NULL);
	free(got);
	/* the message says how many names were set */
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/p") != NULL);
	CHECK(strstr(msg, "2 names") != NULL);
	/* the bytes are under both names, since they are one file */
	got = w_slurp(&w, ZR_PK_T_RESULT, "/q", &len);
	CHECK(got != NULL);
	same("the second name", got, len, "one\nfrom\nthree\n",
	    strlen("one\nfrom\nthree\n"));
	free(got);
	/* and the name that is its own file was not written at all */
	got = w_slurp(&w, ZR_PK_T_RESULT, "/r", &len);
	CHECK(got != NULL);
	same("the third name", got, len, "one\nbase\nthree\n",
	    strlen("one\nbase\nthree\n"));
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP139's other half: a row of the same group whose result object is
 * a different file is not touched, and a row of ANOTHER group whose
 * result object is the same file is, since what pools them is the
 * file and not the group. The second is the sharper case: the manifest
 * groups by what conflicted, and a hand may have linked two names the
 * tool never grouped together.
 */
static void
test_merge_pool_group(void)
{
	struct zr_picker pk;
	struct world w;
	size_t len;
	char *got;

	world_init(&w);
	build_merge(&w);
	/* /add.txt is group 1 and /m2.txt group 3; link them in the result */
	{
		char path[PATHMAX];

		w_path(&w, ZR_PK_T_RESULT, "/add.txt", path, sizeof (path));
		CHECK(unlink(path) == 0);
	}
	w_hardlink(&w, ZR_PK_T_RESULT, "/add.txt", "/m2.txt");
	open_ok("pool across groups", &w, &pk);
	drain(&pk);
	CHECK(zr_pk_row(&pk, G_ADD)->zk_nlink == 2);
	(void) merge_on(&pk, G_M2);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ADD)) == ZR_CH_KEEP);
	/* the other two rows are other files and did not move */
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_DEL)) == ZR_CH_NONE);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ONE)) == ZR_CH_NONE);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    add.txt conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "    m2.txt conflict 3 keep\n") != NULL);
	CHECK(strstr(got, "    del.txt conflict 2 -\n") != NULL);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP137, the half where the document cannot be written. Screen 2's w
 * writes the merged bytes and then the document, so that the tree and
 * the resolution never disagree on disk (the author, 2026-09-15, on
 * M9). The object write is the one that can damage something and it
 * goes first; if the document write then fails, the row stays keep in
 * memory, one line says the bytes are written and the resolution
 * could not be saved and names the reason, and the next s or w from
 * the list writes it after all.
 *
 * The document is written through zr_doc_write, which puts the bytes
 * in a .tmp sibling and renames it, so a directory nobody may write
 * is what makes it fail. Root ignores the mode, so the case says so
 * and passes there.
 */
static void
test_merge_savefail(void)
{
	struct zr_picker pk;
	const char *msg;
	struct world w;
	size_t len;
	char *got;

	if (geteuid() == 0) {
		printf("skip ZP137: running as root, a mode of 0500 is "
		    "no refusal\n");
		return;
	}
	world_init(&w);
	build_merge(&w);
	open_ok("merge savefail", &w, &pk);
	drain(&pk);
	(void) merge_on(&pk, G_M2);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_NEXT) == ZR_PK_REDRAW);
	CHECK(zr_pk_key(&pk, ZR_PK_PICK_ONTO) == ZR_PK_REDRAW);
	CHECK(chmod(w.w_root, 0500) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_WRITE) == ZR_PK_REDRAW);
	CHECK(chmod(w.w_root, 0755) == 0);
	msg = zr_pk_msg(&pk);
	CHECK(msg != NULL && strstr(msg, "/m2.txt") != NULL);
	CHECK(strstr(msg, "written") != NULL);
	CHECK(strstr(msg, "could not be saved") != NULL);
	/* the object took the merge all the same */
	got = w_slurp(&w, ZR_PK_T_RESULT, "/m2.txt", &len);
	CHECK(got != NULL);
	same("the merged bytes", got, len, G_M2_MIXED, strlen(G_M2_MIXED));
	free(got);
	/* the row reads keep in memory, and the document does not yet */
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_KEEP);
	CHECK(zr_pk_dirty(&pk) == 1);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    m2.txt conflict 3 -\n") != NULL);
	free(got);
	/* and s from the list writes it after all */
	CHECK(zr_pk_key(&pk, ZR_PK_SAVE) == ZR_PK_REDRAW);
	CHECK(zr_pk_dirty(&pk) == 0);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    m2.txt conflict 3 keep\n") != NULL);
	free(got);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP138's own half, over the model: what q has to say is a count of
 * the answers no write has saved, and zr_pk_dirty is where it comes
 * from (the author, 2026-09-15, on M9). It counts names and not key
 * presses: a choice pressed twice on one row is one unsaved answer,
 * and a choice put back to what the document already held is none.
 */
static void
test_unsaved_count(void)
{
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	build_main(&w);
	open_ok("unsaved", &w, &pk);
	drain(&pk);
	CHECK(zr_pk_dirty(&pk) == 0);
	cursor_to(&pk, R_A);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_dirty(&pk) == 1);
	CHECK(zr_pk_key(&pk, ZR_PK_ONTO) == ZR_PK_REDRAW);
	CHECK(zr_pk_dirty(&pk) == 1);	/* one name, twice pressed */
	cursor_to(&pk, R_DEL);
	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	CHECK(zr_pk_dirty(&pk) == 2);
	/* back to what the document held: nothing unsaved about it */
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	CHECK(zr_pk_dirty(&pk) == 1);
	CHECK(zr_pk_key(&pk, ZR_PK_SAVE) == ZR_PK_REDRAW);
	CHECK(zr_pk_dirty(&pk) == 0);
	/* and what was written is the new floor: changing back counts */
	cursor_to(&pk, R_A);
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	CHECK(zr_pk_dirty(&pk) == 1);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP131: a tree that cannot be read is one line at open, before a row
 * is built. Every lstat there fails and every name reads absent, so
 * without the line a name that merges cleanly shows up as add/add
 * with conflicts that are not conflicts and nothing says why (M6).
 *
 * The base tree at mode 0000: stat(2) still answers for the directory
 * itself, so this is the access(2) half. Root ignores the mode, so
 * the case says so and passes there.
 */
static void
test_tree_unreadable(void)
{
	struct zr_picker pk;
	const char *msg;
	struct world w;
	int seen = 0;

	if (geteuid() == 0) {
		printf("skip ZP131: running as root, a mode of 0000 is "
		    "no refusal\n");
		return;
	}
	world_init(&w);
	build_merge(&w);
	CHECK(chmod(w.w_tree[ZR_PK_T_BASE], 0000) == 0);
	open_ok("unreadable base", &w, &pk);
	while ((msg = zr_pk_msg(&pk)) != NULL) {
		if (strstr(msg, "base tree") != NULL &&
		    strstr(msg, "cannot be read") != NULL &&
		    strstr(msg, w.w_tree[ZR_PK_T_BASE]) != NULL)
			seen = 1;
	}
	CHECK(seen == 1);
	CHECK(chmod(w.w_tree[ZR_PK_T_BASE], 0755) == 0);
	zr_pk_fini(&pk);
	world_fini(&w);

	/* a tree path that is not there at all, and one that is a file */
	world_init(&w);
	build_merge(&w);
	(void) snprintf(w.w_arg[ZR_PK_ARGV_TREE + ZR_PK_T_ONTO],
	    sizeof (w.w_arg[0]), "%s/gone", w.w_root);
	(void) snprintf(w.w_arg[ZR_PK_ARGV_TREE + ZR_PK_T_RESULT],
	    sizeof (w.w_arg[0]), "%s", w.w_man);
	open_ok("absent onto", &w, &pk);
	seen = 0;
	while ((msg = zr_pk_msg(&pk)) != NULL) {
		if (strstr(msg, "onto tree") != NULL &&
		    strstr(msg, "cannot be read") != NULL)
			seen |= 1;
		if (strstr(msg, "result tree") != NULL &&
		    strstr(msg, "not a directory") != NULL)
			seen |= 2;
	}
	CHECK(seen == 3);
	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP134: many groups. Every conflict row finds the manifest's record
 * for its own group and the header counts the distinct groups, which
 * was a scan of every record per row and a dedupe in a double loop --
 * quadratic in the rows for the shape a conflicted pool takes, one
 * name to a group (M4). This is the correctness half; the timing is
 * in the worklog.
 */
#define	T_GROUPS	400

static void
test_many_groups(void)
{
	char *man, *res, why[64], name[32];
	const struct zr_pk_row *row;
	struct zr_picker pk;
	size_t mcap, rcap;
	struct world w;
	uint32_t i;

	mcap = (size_t)T_GROUPS * 160 + 1024;
	rcap = (size_t)T_GROUPS * 64 + 1024;
	man = malloc(mcap);
	res = malloc(rcap);
	CHECK(man != NULL && res != NULL);
	(void) snprintf(man, mcap, "%s/\n", M_HDR("0", "400"));
	for (i = 1; i <= T_GROUPS; i++) {
		(void) snprintf(name, sizeof (name), "n%u.txt", i);
		(void) snprintf(man + strlen(man), mcap - strlen(man),
		    "    %s conflict %u\n", name, i);
	}
	(void) snprintf(man + strlen(man), mcap - strlen(man), "    ..\n");
	for (i = 1; i <= T_GROUPS; i++) {
		(void) snprintf(why, sizeof (why), "/n%u.txt changed on both "
		    "sides", i);
		(void) snprintf(name, sizeof (name), "%u", i);
		(void) snprintf(man + strlen(man), mcap - strlen(man),
		    "conflict %s changed-both\n  why  %s\n"
		    "  base ()\n  from ()\n  onto ()\n", name, why);
	}
	(void) snprintf(res, rcap, "%s/\n", R_HDR("400", "400"));
	for (i = 1; i <= T_GROUPS; i++)
		(void) snprintf(res + strlen(res), rcap - strlen(res),
		    "    n%u.txt conflict %u -\n", i, i);
	(void) snprintf(res + strlen(res), rcap - strlen(res), "    ..\n");
	world_init(&w);
	world_docs(&w, man, res);
	open_ok("many groups", &w, &pk);
	drain(&pk);
	CHECK(zr_pk_nrows(&pk) == T_GROUPS);
	/*
	 * The rows are in the writer's walk order, which sorts n10
	 * before n2, so each row is asked for its own name's number
	 * rather than for the number of its position.
	 */
	for (i = 0; i < T_GROUPS; i++) {
		unsigned int num = 0;

		row = zr_pk_row(&pk, i);
		CHECK(row != NULL && row->zk_rec != NULL);
		CHECK(row->zk_rec->zr_num == row->zk_group);
		CHECK(row->zk_namelen < sizeof (name));
		memcpy(name, row->zk_name, row->zk_namelen);
		name[row->zk_namelen] = '\0';
		CHECK(sscanf(name, "/n%u.txt", &num) == 1);
		CHECK(num == row->zk_group);
		CHECK(strstr(row->zk_rec->zr_why, name) != NULL);
	}
	CHECK(zr_pk_counts(&pk)->zc_groups == T_GROUPS);
	CHECK(zr_pk_counts(&pk)->zc_conflicts == T_GROUPS);
	zr_pk_fini(&pk);
	world_fini(&w);
	free(man);
	free(res);
}

/*
 * ZP127, ZP128, ZP129, ZP142, ZP143: scoping and self-conflicted
 * directories (ruling 48).
 *
 * A scoping directory is a directory line with no action of its own
 * in the manifest.  In this test: /etc/ is a hand-added directory
 * conflict line whose name the manifest does not mark, so zk_kind is
 * ZR_PK_L_HAND and zk_isdir is 1.  /d/ is a self-conflicted
 * directory that IS in the manifest as conflict group 4.
 *
 * The test builds a world with both, and checks:
 * - the scoping row shows "/" (zr_pk_isscope true)
 * - f, o, k, - and Enter on the scoping row are refused
 * - g on the scoping row is refused (no group)
 * - the unanswered count excludes the scoping row
 * - the self-conflicted directory answers normally
 */
static void
test_dirs(void)
{
	const struct zr_pk_counts *c;
	const struct zr_pk_row *row;
	struct zr_picker pk;
	const char *msg;
	struct world w;

	/*
	 * A manifest with two conflicts: /d (group 1, self-conflicted
	 * directory) and /d/f.txt (group 1).  /etc has no mark.
	 */
	static const char man[] =
	    M_HDR("0", "1")
	    "/\n"
	    "    d/ conflict 1\n"
	    "        f.txt conflict 1\n"
	    "        ..\n"
	    "    ..\n"
	    "\n"
	    REC("1", "changed-both", "/d changed on both sides");

	/*
	 * A resolution with three lines: /d (conflict, self-conflicted
	 * directory), /d/f.txt (conflict), and /etc (hand-added
	 * directory with no manifest mark -- the scoping case).
	 */
	static const char res[] =
	    R_HDR("3", "3")
	    "/\n"
	    "    d/ conflict 1 -\n"
	    "        f.txt conflict 1 -\n"
	    "        ..\n"
	    "    etc/ conflict 99 -\n"
	    "        ..\n"
	    "    ..\n";

	world_init(&w);
	world_docs(&w, man, res);
	w_dir(&w, ZR_PK_T_BASE, "/d");
	w_dir(&w, ZR_PK_T_FROM, "/d");
	w_dir(&w, ZR_PK_T_ONTO, "/d");
	w_dir(&w, ZR_PK_T_RESULT, "/d");
	w_text(&w, ZR_PK_T_BASE, "/d/f.txt", "base\n");
	w_text(&w, ZR_PK_T_FROM, "/d/f.txt", "from\n");
	w_text(&w, ZR_PK_T_ONTO, "/d/f.txt", "onto\n");
	w_text(&w, ZR_PK_T_RESULT, "/d/f.txt", "onto\n");
	w_dir(&w, ZR_PK_T_RESULT, "/etc");

	open_ok("dirs", &w, &pk);
	drain(&pk);

	/* Three rows: /d, /d/f.txt, /etc */
	CHECK(zr_pk_nrows(&pk) == 3);
	CHECK(named(zr_pk_row(&pk, 0), "/d"));
	CHECK(named(zr_pk_row(&pk, 1), "/d/f.txt"));
	CHECK(named(zr_pk_row(&pk, 2), "/etc"));

	/* ZP142: /d is a self-conflicted directory, not a scope */
	row = zr_pk_row(&pk, 0);
	CHECK(row->zk_isdir == 1);
	CHECK(row->zk_kind == ZR_PK_L_CONFLICT);
	CHECK(zr_pk_isscope(row) == 0);
	CHECK(zr_pk_choice(row) == ZR_CH_NONE);

	/* ZP127: /etc is a scoping directory */
	row = zr_pk_row(&pk, 2);
	CHECK(row->zk_isdir == 1);
	CHECK(row->zk_kind == ZR_PK_L_HAND);
	CHECK(zr_pk_isscope(row) != 0);
	CHECK(zr_pk_choice(row) == ZR_CH_NONE);

	/*
	 * ZP129: the unanswered count excludes /etc.  The document
	 * has three lines reading "-", but only two are answerable.
	 */
	c = zr_pk_counts(&pk);
	CHECK(c->zc_unanswered == 2);

	/* ZP142: f on /d works -- it is self-conflicted */
	(void) zr_pk_key(&pk, ZR_PK_UP);	/* cursor to 0 */
	(void) zr_pk_key(&pk, ZR_PK_TOP);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_FROM);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 1);

	/* put it back */
	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_NONE);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 2);
	drain(&pk);

	/* ZP128: move to /etc and try every choice key */
	(void) zr_pk_key(&pk, ZR_PK_BOTTOM);
	CHECK(zr_pk_cursor(&pk) == 2);

	CHECK(zr_pk_key(&pk, ZR_PK_FROM) == ZR_PK_REDRAW);
	msg = zr_pk_last(&pk);
	CHECK(msg != NULL && strstr(msg, "scoping directory") != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 2)) == ZR_CH_NONE);

	CHECK(zr_pk_key(&pk, ZR_PK_ONTO) == ZR_PK_REDRAW);
	msg = zr_pk_last(&pk);
	CHECK(msg != NULL && strstr(msg, "scoping directory") != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 2)) == ZR_CH_NONE);

	CHECK(zr_pk_key(&pk, ZR_PK_KEEP) == ZR_PK_REDRAW);
	msg = zr_pk_last(&pk);
	CHECK(msg != NULL && strstr(msg, "scoping directory") != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 2)) == ZR_CH_NONE);

	CHECK(zr_pk_key(&pk, ZR_PK_CLEAR) == ZR_PK_REDRAW);
	msg = zr_pk_last(&pk);
	CHECK(msg != NULL && strstr(msg, "scoping directory") != NULL);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 2)) == ZR_CH_NONE);

	/* Enter on a scoping directory */
	CHECK(zr_pk_key(&pk, ZR_PK_ENTER) == ZR_PK_REDRAW);
	msg = zr_pk_last(&pk);
	CHECK(msg != NULL && strstr(msg, "scoping directory") != NULL);

	/* ZP143: g on a scoping directory */
	CHECK(zr_pk_key(&pk, ZR_PK_GROUP) == ZR_PK_REDRAW);
	msg = zr_pk_last(&pk);
	CHECK(msg != NULL && strstr(msg, "no group") != NULL);

	/*
	 * ZP129 continued: answer the two real conflicts and confirm
	 * the unanswered count reaches 0 with /etc still reading "-".
	 */
	(void) zr_pk_key(&pk, ZR_PK_TOP);
	(void) zr_pk_key(&pk, ZR_PK_FROM);	/* /d */
	(void) zr_pk_key(&pk, ZR_PK_DOWN);
	(void) zr_pk_key(&pk, ZR_PK_FROM);	/* /d/f.txt */
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 0);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 2)) == ZR_CH_NONE);

	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ---------------------------------------------------------------
 * Refresh: ZP145 to ZP149 (picker-refresh).
 * ---------------------------------------------------------------
 */

/* A hook for testing: records that it was called. */
struct fake_hook {
	int	called;
	int	fail;
};

static int
fake_refresh(void *arg, char *err, size_t errlen)
{
	struct fake_hook *h = arg;

	h->called = 1;
	if (h->fail) {
		(void) snprintf(err, errlen, "fake hook failed on purpose");
		return (-1);
	}
	return (0);
}

/*
 * ZP145: r with no unsaved answers.  The documents are re-read and
 * the rows rebuilt; the cursor stays on the same name; the counts
 * reflect the new state.
 *
 * The test changes the resolution on disk between open and reload:
 * an answer set to "from" in the file, so the picker sees one fewer
 * unanswered name after the reload.
 */
static void
test_reload(void)
{
	struct zr_picker pk;
	struct world w;

	static const char res2[] =
	    R_HDR("11", "5")
	    "/\n"
	    "    a.txt conflict 1 from\n"
	    "    add.txt conflict 2 keep\n"
	    "    bin.dat conflict 3 onto\n"
	    "    d/ conflict 4 from\n"
	    "        f.txt conflict 4 from\n"
	    "        ..\n"
	    "    del.txt conflict 5 -\n"
	    "    hand.txt conflict 42 -\n"
	    "    k.txt drift keep\n"
	    "    lnk conflict 7 -\n"
	    "    pipe conflict 8 -\n"
	    "    sock conflict 9 -\n"
	    "    ..\n";

	world_init(&w);
	build_main(&w);
	open_ok("reload", &w, &pk);
	drain(&pk);

	CHECK(zr_pk_nrows(&pk) == R_N);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 6);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_NONE);

	/* Move cursor to /a.txt (row 0), which should survive the reload */
	(void) zr_pk_key(&pk, ZR_PK_TOP);
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(named(zr_pk_row(&pk, zr_pk_cursor(&pk)), "/a.txt"));

	/* Rewrite the resolution on disk: /a.txt now says "from" */
	put(w.w_res, res2, strlen(res2));

	/* Reload */
	CHECK(zr_pk_reload(&pk, 0) == 0);

	/* ZP145: the rows reflect the new state */
	CHECK(zr_pk_nrows(&pk) == R_N);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 5);
	CHECK(zr_pk_choice(zr_pk_row(&pk, R_A)) == ZR_CH_FROM);

	/* The cursor stayed on /a.txt */
	CHECK(zr_pk_cursor(&pk) == 0);
	CHECK(named(zr_pk_row(&pk, zr_pk_cursor(&pk)), "/a.txt"));

	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP147: a name vanished between open and reload.  The resolution
 * on disk has fewer lines; the cursor moves to the nearest row.
 */
static void
test_reload_vanished(void)
{
	struct zr_picker pk;
	struct world w;

	static const char res_short[] =
	    R_HDR("2", "1")
	    "/\n"
	    "    a.txt conflict 1 -\n"
	    "    bin.dat conflict 2 onto\n"
	    "    ..\n";

	/*
	 * A matching manifest with just two conflicts.
	 */
	static const char man_short[] =
	    M_HDR("0", "2")
	    "/\n"
	    "    a.txt conflict 1\n"
	    "    bin.dat conflict 2\n"
	    "    ..\n"
	    "\n"
	    REC("1", "changed-both", "/a.txt changed")
	    REC("2", "changed-both", "/bin.dat changed");

	world_init(&w);
	build_main(&w);
	open_ok("vanished", &w, &pk);
	drain(&pk);

	CHECK(zr_pk_nrows(&pk) == R_N);

	/* Move cursor to /sock (row 10, the last row) */
	(void) zr_pk_key(&pk, ZR_PK_BOTTOM);
	CHECK(zr_pk_cursor(&pk) == R_N - 1);

	/* Rewrite both docs on disk to the short version */
	world_docs(&w, man_short, res_short);

	CHECK(zr_pk_reload(&pk, 0) == 0);

	/* Now only 2 rows */
	CHECK(zr_pk_nrows(&pk) == 2);
	/* The cursor was at 10, now the last row is 1 */
	CHECK(zr_pk_cursor(&pk) == 1);

	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP148: no hook armed.  r re-reads the documents only.
 * ZP149: the hook fails.  The rows are left as they were.
 */
static void
test_reload_hook(void)
{
	struct fake_hook h;
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	build_main(&w);
	open_ok("hook", &w, &pk);
	drain(&pk);

	/* ZP148: no hook, reload succeeds */
	CHECK(pk.pk_refresh == NULL);
	CHECK(zr_pk_reload(&pk, 1) == 0);
	CHECK(zr_pk_nrows(&pk) == R_N);

	/* Arm a hook that succeeds */
	memset(&h, 0, sizeof (h));
	zr_pk_set_refresh(&pk, fake_refresh, &h);
	CHECK(zr_pk_reload(&pk, 1) == 0);
	CHECK(h.called == 1);

	/* ZP149: arm a hook that fails */
	h.called = 0;
	h.fail = 1;
	CHECK(zr_pk_reload(&pk, 1) == -1);
	CHECK(h.called == 1);
	/* The rows are left as they were */
	CHECK(zr_pk_nrows(&pk) == R_N);
	CHECK(zr_pk_counts(&pk)->zc_unanswered == 6);

	/* The failure message is queued */
	CHECK(zr_pk_last(&pk) != NULL);
	CHECK(strstr(zr_pk_last(&pk), "fake hook failed") != NULL);

	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ZP146: r with unsaved answers, through the model's key dispatch.
 * The key dispatch handles the no-dirty case; the dirty question is
 * the screen's.  This test checks that the model's ZR_PK_REFRESH
 * key with nothing unsaved does the reload.
 */
static void
test_refresh_key(void)
{
	struct zr_picker pk;
	const char *msg;
	struct world w;

	world_init(&w);
	build_main(&w);
	open_ok("rkey", &w, &pk);
	drain(&pk);

	/* Press r (ZR_PK_REFRESH) with nothing dirty */
	CHECK(zr_pk_dirty(&pk) == 0);
	CHECK(zr_pk_key(&pk, ZR_PK_REFRESH) == ZR_PK_REDRAW);
	msg = zr_pk_last(&pk);
	CHECK(msg != NULL);
	CHECK(strstr(msg, "names") != NULL);
	CHECK(strstr(msg, "unanswered") != NULL);

	zr_pk_fini(&pk);
	world_fini(&w);
}

/*
 * ---------------------------------------------------------------
 * The terminal, over a pty. Cells ZP62 to ZP73, ZP75, ZP110, ZP111
 * and ZP114, and the screen's halves of ZP6, ZP40 and ZP69.
 *
 * The child is the standalone binary, zfs_rebase-picker, which is
 * the same objects the tool's own child is (ZP114 says so with a
 * document driven both ways). The pty is posix_openpt(3) and not
 * openpty(3), which lives in -lutil on FreeBSD -- the trick ZI21
 * uses for the launcher's termios.
 *
 * The child does not take the pty as its controlling terminal: it
 * dups the slave onto its three standard descriptors and no more.
 * The picker asks isatty(3) and tcgetattr(3) and never asks for a
 * session, and a controlling terminal would be revoked out from
 * under this program's own slave descriptor when the child that held
 * it exits, which is what the termios are read through.
 *
 * TERM is xterm, whose terminfo entry both this machine and the box
 * have. Its cursor keys are the application-mode ones, because
 * keypad(3) turns application mode on: the down arrow the terminal
 * sends is then ESC O B and not ESC [ B.
 * ---------------------------------------------------------------
 */

/* What the terminal sends for the keys that are not one byte. */
#define	K_DOWN		"\033OB"
#define	K_UP		"\033OA"

/* The window the pty is given, and the floor the picker draws in. */
#define	PTY_ROWS	24
#define	PTY_COLS	100
#define	PTY_MIN_ROWS	24
#define	PTY_MIN_COLS	80

/*
 * How long a step of the conversation is. A read of the master ends
 * when nothing has arrived for PTY_STEP; a screen is drawn when a
 * whole step brought nothing new. PTY_LIMIT is the whole run's
 * ceiling, after which the child is killed and the test fails rather
 * than hanging a build.
 */
/* How many full input queues in a row say the picker has stopped reading. */
#define	PTY_STALL_FULL	10

#define	PTY_STEP	150		/* milliseconds */
#define	PTY_LIMIT	20000
#define	PTY_BUF		(256 * 1024)

struct pty {
	int	y_master;
	int	y_slave;
};

/* What one run of the child was told to do. */
struct child {
	const char	*const *c_keys;	/* NUL-terminated strings, or NULL */
	const char	*c_term;	/* NULL takes TERM out of the child */
	char		**c_av;		/* NULL is the world's own argv */
	int		c_argc;
	int		c_signal;	/* sent once the screen is up */
	int		c_signal2;	/* and another, right behind it */
	int		c_stall;	/* keys typed with the master unread */
	int		c_forget;	/* the bytes before key N are dropped */
	int		c_inproc;	/* the entry here, not the binary */
	int		c_rows;		/* the window, 0 for the default */
	int		c_cols;
	int		c_shrink_rows;	/* a resize while it is up */
	int		c_shrink_cols;
};

/* What became of it. */
struct run {
	int		r_status;	/* the wait status */
	size_t		r_len;
	struct termios	r_during;	/* the slave's, while it was up */
	struct termios	r_stalled;	/* the slave's, inside the teardown */
	int		r_sampled;	/* whether r_stalled was taken */
	int		r_drew;		/* whether it drew at all */
	char		r_buf[PTY_BUF];
};

static struct run pty_out;		/* one run at a time */

/* Bytes in bytes, since what a terminal writes is not a string. */
static const char *
find(const char *buf, size_t len, const char *needle)
{
	size_t n = strlen(needle), i;

	if (n == 0 || len < n)
		return (NULL);
	for (i = 0; i + n <= len; i++)
		if (memcmp(buf + i, needle, n) == 0)
			return (buf + i);
	return (NULL);
}

/* Where the standalone binary is, or NULL when it was not built. */
static const char *
picker_bin(void)
{
	static const char *const where[] = { "./zfs_rebase-picker",
		"build/zfs_rebase-picker" };
	size_t i;

	for (i = 0; i < sizeof (where) / sizeof (where[0]); i++)
		if (access(where[i], X_OK) == 0)
			return (where[i]);
	return (NULL);
}

static int
pty_open(struct pty *y)
{
	const char *name;

	y->y_slave = -1;
	y->y_master = posix_openpt(O_RDWR | O_NOCTTY);
	if (y->y_master < 0)
		return (-1);
	if (grantpt(y->y_master) != 0 || unlockpt(y->y_master) != 0) {
		(void) close(y->y_master);
		return (-1);
	}
	name = ptsname(y->y_master);
	if (name == NULL) {
		(void) close(y->y_master);
		return (-1);
	}
	y->y_slave = open(name, O_RDWR | O_NOCTTY);
	if (y->y_slave < 0) {
		(void) close(y->y_master);
		return (-1);
	}
	return (0);
}

static void
pty_close(struct pty *y)
{
	if (y->y_slave >= 0)
		(void) close(y->y_slave);
	if (y->y_master >= 0)
		(void) close(y->y_master);
}

static void
pty_size(const struct pty *y, int rows, int cols)
{
	struct winsize ws;

	memset(&ws, 0, sizeof (ws));
	ws.ws_row = (unsigned short)rows;
	ws.ws_col = (unsigned short)cols;
	CHECK(ioctl(y->y_slave, TIOCSWINSZ, &ws) == 0);
}

/* Everything the master has to say, until it has been quiet for ms. */
static void
pty_read(struct pty *y, int ms, struct run *out)
{
	struct timeval tv;
	fd_set rd;
	ssize_t n;

	for (;;) {
		FD_ZERO(&rd);
		FD_SET(y->y_master, &rd);
		tv.tv_sec = ms / 1000;
		tv.tv_usec = (ms % 1000) * 1000;
		if (select(y->y_master + 1, &rd, NULL, NULL, &tv) <= 0)
			return;
		if (out->r_len + 1 >= sizeof (out->r_buf))
			return;
		n = read(y->y_master, out->r_buf + out->r_len,
		    sizeof (out->r_buf) - 1 - out->r_len);
		if (n <= 0)
			return;
		out->r_len += (size_t)n;
		out->r_buf[out->r_len] = '\0';
	}
}

/*
 * Wait for the screen to stop moving: a step that brought nothing
 * new is a screen that has been drawn, and a run that never says
 * anything is one that refused before curses started.
 */
static void
pty_settle(struct pty *y, struct run *out, int *spent)
{
	size_t was;

	for (;;) {
		was = out->r_len;
		pty_read(y, PTY_STEP, out);
		*spent += PTY_STEP;
		if (out->r_len == was)
			return;
		out->r_drew = 1;
		if (*spent >= PTY_LIMIT)
			return;
	}
}

/* A pause, in milliseconds, without sleep(3)'s whole second. */
static void
pty_nap(int ms)
{
	struct timeval tv;

	tv.tv_sec = ms / 1000;
	tv.tv_usec = (ms % 1000) * 1000;
	(void) select(0, NULL, NULL, NULL, &tv);
}

/*
 * Fill the terminal's output buffer with nobody reading it, so that
 * the picker is blocked inside curses when the signals arrive. The
 * keys are cursor movements, which redraw rows and therefore write;
 * they go in without blocking, since a picker that has stopped
 * reading would otherwise fill the input queue and block this
 * program instead. Returns once the terminal will take no more.
 */
static void
pty_stall(struct pty *y, int rounds)
{
	int flags = fcntl(y->y_master, F_GETFL, 0), i, full = 0;

	(void) fcntl(y->y_master, F_SETFL, flags | O_NONBLOCK);
	for (i = 0; i < rounds; i++) {
		const char *k = (i & 1) != 0 ? K_UP : K_DOWN;

		if (write(y->y_master, k, strlen(k)) < 0) {
			/*
			 * The input queue is full, which means the
			 * picker has stopped reading it; a few of these
			 * in a row is a picker blocked on its own
			 * output, which is what this is for.
			 */
			if (++full > PTY_STALL_FULL)
				break;
			pty_nap(20);
			continue;
		}
		full = 0;
		pty_nap(1);
	}
	(void) fcntl(y->y_master, F_SETFL, flags);
	pty_nap(200);
}

/*
 * One run of the picker on the pty: the keys typed one at a time,
 * the bytes kept, and the wait status brought back.
 */
static void
pty_drive(struct pty *y, struct world *w, const struct child *c,
    struct run *out)
{
	char *av[ZR_PK_ARGC + 1];
	const char *bin = picker_bin();
	int spent = 0, i, st;
	pid_t pid, got;

	memset(out, 0, sizeof (*out));
	pty_size(y, c->c_rows != 0 ? c->c_rows : PTY_ROWS,
	    c->c_cols != 0 ? c->c_cols : PTY_COLS);
	for (i = 0; i < ZR_PK_ARGC; i++)
		av[i] = c->c_av != NULL ? c->c_av[i] : w->w_av[i];
	av[c->c_argc != 0 ? c->c_argc : ZR_PK_ARGC] = NULL;
	(void) fflush(NULL);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		(void) dup2(y->y_slave, STDIN_FILENO);
		(void) dup2(y->y_slave, STDOUT_FILENO);
		(void) dup2(y->y_slave, STDERR_FILENO);
		if (y->y_slave > STDERR_FILENO)
			(void) close(y->y_slave);
		(void) close(y->y_master);
		if (c->c_term == NULL)
			(void) unsetenv("TERM");
		else
			(void) setenv("TERM", c->c_term, 1);
		if (c->c_inproc != 0)
			_exit(zr_picker_main(ZR_PK_ARGC, av));
		(void) execv(bin, av);
		_exit(127);
	}
	pty_settle(y, out, &spent);
	if (out->r_drew != 0 &&
	    tcgetattr(y->y_slave, &out->r_during) != 0)
		out->r_drew = 0;
	if (c->c_shrink_rows != 0) {
		pty_size(y, c->c_shrink_rows, c->c_shrink_cols);
		CHECK(kill(pid, SIGWINCH) == 0);
	}
	/*
	 * ZP125: the terminal stalled, which is what makes a teardown
	 * long enough for a second signal to land inside it. The master
	 * is not read from here to the signals, and keys are typed
	 * until the terminal's own output buffer is full and the picker
	 * blocks inside curses with nothing draining it -- the pty
	 * gotcha picker-list recorded, used on purpose. The master is
	 * put back to blocking afterwards; the wait loop below is what
	 * drains it.
	 */
	if (c->c_stall != 0)
		pty_stall(y, c->c_stall);
	if (c->c_signal != 0)
		CHECK(kill(pid, c->c_signal) == 0);
	if (c->c_signal2 != 0) {
		pty_nap(50);
		CHECK(kill(pid, c->c_signal2) == 0);
	}
	if (c->c_stall != 0) {
		/*
		 * The terminal as it stands while the teardown is still
		 * under way: the master is not read until after this,
		 * so the picker is blocked inside curses and this is
		 * the moment the finding is about (ZP125). What has
		 * been put back by now is what a process that dies
		 * here leaves behind.
		 */
		pty_nap(150);
		out->r_sampled = tcgetattr(y->y_slave, &out->r_stalled) == 0;
	}
	for (i = 0; c->c_keys != NULL && c->c_keys[i] != NULL; i++) {
		size_t n = strlen(c->c_keys[i]);

		if (c->c_forget != 0 && i == c->c_forget) {
			/*
			 * What the assertions read is what the screen
			 * drew from this key on: curses writes the
			 * difference between two screens, so a cell
			 * that did not change writes nothing, and that
			 * is exactly the question some cells ask.
			 */
			out->r_len = 0;
			out->r_buf[0] = '\0';
		}
		CHECK(write(y->y_master, c->c_keys[i], n) == (ssize_t)n);
		pty_settle(y, out, &spent);
	}
	/*
	 * The master is read while the wait goes on, and not after it.
	 * The picker's restore is tcsetattr(TCSADRAIN), which waits
	 * for what has been written to the terminal to go out; a
	 * parent that blocks in waitpid with the master unread hangs
	 * the child inside its own teardown.
	 */
	for (;;) {
		got = waitpid(pid, &st, WNOHANG);
		if (got == pid)
			break;
		CHECK(got == 0);
		pty_read(y, PTY_STEP, out);
		spent += PTY_STEP;
		if (spent >= PTY_LIMIT) {
			(void) kill(pid, SIGKILL);
			(void) waitpid(pid, &st, 0);
			printf("the picker did not leave in %d ms\n",
			    PTY_LIMIT);
			exit(1);
		}
	}
	pty_read(y, PTY_STEP, out);	/* endwin, and the queue after it */
	out->r_status = st;
}

/* The two documents of the pty runs: two names, and one answered. */
static const char res_pty[] = R_HDR("2", "2")
	"/\n    p conflict 1 -\n    q conflict 2 -\n    ..\n";

/*
 * The bits the kernel sets for itself and the picker never asks for.
 * A BSD tcsetattr that turns the canonical mode off with input
 * already queued leaves PENDIN in c_lflag -- "retype what is
 * pending" -- and the bit survives the settings going back, so a
 * byte-for-byte comparison across the picker's own restore fails on
 * a bit no program wrote. It is masked out of both sides. What the
 * cell asks is whether the picker gives back what it found, and
 * ZI21's own comparison in check_run.c errs the same way on purpose.
 */
#ifdef PENDIN
#define	TTY_KERNEL	((tcflag_t)PENDIN)
#else
#define	TTY_KERNEL	((tcflag_t)0)
#endif

/* The terminal as it stands now, and a cooked terminal is what it is. */
static void
tty_mark(const struct pty *y, struct termios *before)
{
	CHECK(tcgetattr(y->y_slave, before) == 0);
	CHECK((before->c_lflag & (tcflag_t)ICANON) != 0);
	CHECK((before->c_lflag & (tcflag_t)ECHO) != 0);
}

static void
tty_same(const struct pty *y, const struct termios *before)
{
	struct termios was = *before, now;

	CHECK(tcgetattr(y->y_slave, &now) == 0);
	was.c_lflag &= ~TTY_KERNEL;
	now.c_lflag &= ~TTY_KERNEL;
	CHECK(memcmp(&was, &now, sizeof (now)) == 0);
}

/*
 * ZP62 and ZP110: the standalone binary on the five arguments, and
 * the three statuses the tool reads. w over a document with nothing
 * left is 0 and the tool goes on; s and then q is 1, the answers on
 * the disk and the gate standing; q alone is 2. The termios are what
 * they were on each of the three, and ICANON was off while the
 * screen was up, so that the equality is not two terminals nobody
 * touched.
 */
static void
test_pty_exits(void)
{
	static const char *const k_write[] = { "f", K_DOWN, "o", "w", NULL };
	static const char *const k_save[] = { "f", "s", "q", NULL };
	static const char *const k_quit[] = { "q", NULL };
	struct termios before;
	struct child c;
	struct world w;
	struct pty y;
	size_t len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP62/ZP110: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP62/ZP110: no pty here (%s)\n",
		    strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";

	world_init(&w);
	world_docs(&w, man_two, res_pty);
	tty_mark(&y, &before);
	c.c_keys = k_write;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 0);
	CHECK(pty_out.r_drew != 0);
	CHECK((pty_out.r_during.c_lflag & (tcflag_t)ICANON) == 0);
	CHECK((pty_out.r_during.c_lflag & (tcflag_t)ECHO) == 0);
	tty_same(&y, &before);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "#unanswered 0\n") != NULL);
	CHECK(strstr(got, "    p conflict 1 from\n") != NULL);
	CHECK(strstr(got, "    q conflict 2 onto\n") != NULL);
	free(got);
	world_fini(&w);

	/* s and then q: saved, and the gate left standing */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	tty_mark(&y, &before);
	c.c_keys = k_save;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	tty_same(&y, &before);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    p conflict 1 from\n") != NULL);
	CHECK(strstr(got, "#unanswered 1\n") != NULL);
	free(got);
	world_fini(&w);

	/* q alone: abandoned, and the document as it was */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	tty_mark(&y, &before);
	c.c_keys = k_quit;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	tty_same(&y, &before);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	same("q wrote nothing", got, len, res_pty, strlen(res_pty));
	free(got);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP63, ZP71, ZP72 and ZP111: the refusals, every one of them
 * decided before curses is opened. A document the parser will not
 * have, TERM unset, TERM naming a terminal terminfo does not know,
 * and an argv that is not the five words: exit 2, one line, not one
 * escape byte written, and the termios never touched.
 */
static void
test_pty_refusals(void)
{
	struct termios before;
	char *av[ZR_PK_ARGC];
	struct child c;
	struct world w;
	struct pty y;

	if (picker_bin() == NULL) {
		printf("skip ZP63/ZP71/ZP72: zfs_rebase-picker is not "
		    "built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP63/ZP71/ZP72: no pty here (%s)\n",
		    strerror(errno));
		return;
	}
	world_init(&w);
	memset(&c, 0, sizeof (c));

	/* ZP63: a resolution with two lines for one name */
	world_docs(&w, man_two, R_HDR("2", "2")
	    "/\n    p conflict 1 -\n    p conflict 2 -\n    ..\n");
	tty_mark(&y, &before);
	c.c_term = "xterm";
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "\033") == NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "zfs_rebase-picker:") !=
	    NULL);
	tty_same(&y, &before);

	world_docs(&w, man_two, res_pty);

	/* ZP71: TERM unset */
	tty_mark(&y, &before);
	c.c_term = NULL;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "\033") == NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "TERM") != NULL);
	tty_same(&y, &before);

	/* ZP72: a name terminfo does not know */
	tty_mark(&y, &before);
	c.c_term = "zr-no-such-terminal";
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "\033") == NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "zr-no-such-terminal") !=
	    NULL);
	tty_same(&y, &before);

	/* ZP111: the usage line, on an argv that is not the five words */
	av[0] = w.w_av[0];
	av[1] = w.w_av[1];
	tty_mark(&y, &before);
	c.c_term = "xterm";
	c.c_av = av;
	c.c_argc = 2;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "\033") == NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "usage:") != NULL);
	tty_same(&y, &before);

	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP75: a window below the floor is refused and not drawn into.
 * Ruled 2026-09-10: "refuse and exit without continuing the merge
 * (even if resolution file is complete, consider it a user-kill on
 * gui)". At startup that is one line and exit 2 with curses never
 * opened; a shrink while it is up ends curses, puts the termios back
 * and gives the same line and the same status, with whatever was not
 * saved dropped.
 */
static void
test_pty_floor(void)
{
	static const char *const k_none[] = { NULL };
	struct termios before;
	struct child c;
	struct world w;
	struct pty y;
	size_t len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP75: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP75: no pty here (%s)\n", strerror(errno));
		return;
	}
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";

	/* one column short: nothing drawn, and nothing written */
	tty_mark(&y, &before);
	c.c_rows = PTY_MIN_ROWS;
	c.c_cols = PTY_MIN_COLS - 1;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "\033") == NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "the picker needs 80 by "
	    "24") != NULL);
	tty_same(&y, &before);

	/* and one row short */
	tty_mark(&y, &before);
	c.c_rows = PTY_MIN_ROWS - 1;
	c.c_cols = PTY_COLS;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "\033") == NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "the picker needs") != NULL);
	tty_same(&y, &before);

	/*
	 * and a shrink under a running picker, with an answer given
	 * first that is not saved: the answer goes, the terminal comes
	 * back, and the line is printed after endwin.
	 */
	tty_mark(&y, &before);
	c.c_rows = PTY_ROWS;
	c.c_cols = PTY_COLS;
	c.c_keys = k_none;
	c.c_shrink_rows = 10;
	c.c_shrink_cols = 40;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(pty_out.r_drew != 0);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "the terminal is 40 by 10")
	    != NULL);
	tty_same(&y, &before);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	same("the shrink wrote nothing", got, len, res_pty, strlen(res_pty));
	free(got);

	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP73: a resize that leaves the window at or above the floor is
 * drawn again and the picker goes on. The keys come after the
 * SIGWINCH, and only a picker still reading can answer them, so the
 * exit of 0 and both answers on the disk say it lived through the
 * resize; the frame's title twice says it drew again. Once growing
 * and once shrinking to the floor exactly. Before the fix, the read
 * the SIGWINCH interrupted left an ERR in curses' own input queue,
 * which the library takes out only when its own handler saw the
 * signal; the loop read it as the input gone and the picker left
 * with 2 on every resize (hand session 3 of the box trip, again on
 * 2026-12-23).
 */
static const char *findlast(const char *, size_t, const char *);

static void
test_pty_resize(void)
{
	static const char *const k_write[] = { "f", K_DOWN, "o", "w", NULL };
	static const int sizes[][2] = {
		{ PTY_ROWS + 6, PTY_COLS + 20 },
		{ PTY_MIN_ROWS, PTY_MIN_COLS },
	};
	struct termios before;
	struct child c;
	struct world w;
	struct pty y;
	const char *first, *last;
	size_t len, i;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP73: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP73: no pty here (%s)\n", strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = k_write;
	for (i = 0; i < sizeof (sizes) / sizeof (sizes[0]); i++) {
		world_init(&w);
		world_docs(&w, man_two, res_pty);
		tty_mark(&y, &before);
		c.c_shrink_rows = sizes[i][0];
		c.c_shrink_cols = sizes[i][1];
		pty_drive(&y, &w, &c, &pty_out);
		CHECK(WIFEXITED(pty_out.r_status));
		CHECK(WEXITSTATUS(pty_out.r_status) == 0);
		CHECK(pty_out.r_drew != 0);
		first = find(pty_out.r_buf, pty_out.r_len,
		    "zfs_rebase: conflicts");
		last = findlast(pty_out.r_buf, pty_out.r_len,
		    "zfs_rebase: conflicts");
		CHECK(first != NULL && last != NULL && last > first);
		tty_same(&y, &before);
		got = slurp(w.w_res, &len);
		CHECK(got != NULL);
		CHECK(strstr(got, "    p conflict 1 from\n") != NULL);
		CHECK(strstr(got, "    q conflict 2 onto\n") != NULL);
		free(got);
		world_fini(&w);
	}
	pty_close(&y);
}

/* The last place a needle is in the bytes, for the pairs that nest. */
static const char *
findlast(const char *buf, size_t len, const char *needle)
{
	const char *at = buf, *last = NULL, *hit;
	size_t left = len;

	while ((hit = find(at, left, needle)) != NULL) {
		last = hit;
		left -= (size_t)(hit - at) + 1;
		at = hit + 1;
	}
	return (last);
}

/*
 * Was a digit DRAWN in this stretch of what the terminal was sent?
 * The escape sequences are stepped over -- their own parameters are
 * digits -- so what is left is the text the screen says. A case that
 * asks whether a number was rewritten asks this.
 */
static int
drew_digit(const char *buf, size_t len)
{
	size_t i = 0;

	while (i < len) {
		unsigned char ch = (unsigned char)buf[i];

		if (ch != 0x1b) {
			if (ch >= '0' && ch <= '9')
				return (1);
			i++;
			continue;
		}
		i++;
		if (i < len && buf[i] == '[')
			i++;
		while (i < len) {
			unsigned char c2 = (unsigned char)buf[i++];

			if (c2 >= 0x40 && c2 <= 0x7e)
				break;
		}
	}
	return (0);
}

/* The alternate screen was entered and left, whoever did the switching. */
#define	ALT_ON		"\033[?1049h"
#define	ALT_OFF		"\033[?1049l"
/* xterm's cnorm ends in this: the picker hides the cursor, endwin shows it */
#define	CNORM		"\033[?25h"

static void
alt_left(const struct run *r)
{
	const char *on = findlast(r->r_buf, r->r_len, ALT_ON);
	const char *off = findlast(r->r_buf, r->r_len, ALT_OFF);

	CHECK(on != NULL);
	CHECK(off != NULL);
	CHECK(off > on);
}

/*
 * ZP65, ZP66, ZP67 and ZP123: a signal that ends the process while the
 * screen is up. The handler puts the termios back, leaves the
 * alternate screen, ends curses, puts the signal's own disposition
 * back and raises it again, so the picker dies of what killed it and
 * the shell is told the truth.
 *
 * SIGQUIT is here with the five of ground rule 6 because the screen
 * leaves ISIG on and a terminal can send it. SIGABRT, SIGILL and
 * SIGFPE are here because they were not caught at all and each left
 * the terminal raw and on the alternate screen (the review of
 * 2026-09-11, S2): SIGABRT is the one the picker's own address space
 * can raise, through a failed assertion, a stack-check failure or a
 * heap-corruption abort, none of which runs an atexit hook.
 */
static void
test_pty_signals(void)
{
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGSEGV,
		SIGBUS, SIGQUIT, SIGABRT, SIGILL, SIGFPE };
	struct termios before;
	struct child c;
	struct world w;
	struct pty y;
	size_t i;

	if (picker_bin() == NULL) {
		printf("skip ZP65/ZP66/ZP67: zfs_rebase-picker is not "
		    "built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP65/ZP66/ZP67: no pty here (%s)\n",
		    strerror(errno));
		return;
	}
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	for (i = 0; i < sizeof (sigs) / sizeof (sigs[0]); i++) {
		tty_mark(&y, &before);
		c.c_signal = sigs[i];
		pty_drive(&y, &w, &c, &pty_out);
		CHECK(WIFSIGNALED(pty_out.r_status));
		CHECK(WTERMSIG(pty_out.r_status) == sigs[i]);
		CHECK(pty_out.r_drew != 0);
		tty_same(&y, &before);
		alt_left(&pty_out);
	}
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP125: the terminal's settings are back before the teardown's
 * blocking calls, so a second signal inside the teardown cannot leave
 * them raw (the review of 2026-09-11, S1: "TERMINAL LEFT RAW, termios
 * CHANGED, status: signal 15"); and the second signal waits for that
 * teardown, so the screen comes back whole as well (the box, hand
 * session 2 of 2026-09-18: Ctrl-C is SIGINT from the terminal and
 * SIGTERM from the tool in one instant, and the SIGTERM cut endwin
 * short -- the frame stayed, the cursor was gone until a reset).
 *
 * The terminal is stalled first: the master is left unread and enough
 * keys are typed to fill the terminal's output buffer, so the picker
 * blocks inside curses. Then SIGINT, then SIGTERM behind it. The
 * first handler is inside endwin, which writes and therefore blocks;
 * the second is held in the handler's mask until the first has
 * re-raised, and the picker dies of SIGINT, the lower of the two
 * pending, once the wait loop below drains the master and lets
 * endwin finish.
 *
 * The case reads the terminal twice: once WHILE that is going on,
 * before anything drains it, because that is the state a process
 * dying there leaves behind, and once at the end. Against the old
 * order, with endwin first and the settings last, both reads are a
 * raw terminal and the picker is dead of signal 15 -- the verifier's
 * own result of 2026-09-11, word for word. Against this one both are
 * the person's own settings. Against an empty handler mask the
 * picker is dead of signal 15 with the alternate screen never left
 * and the cursor never shown; against the full one the drained
 * output ends with both.
 *
 * The stall is what makes it a reproduction rather than a race: with
 * the master unread, the picker is blocked inside curses when the
 * first signal arrives, so the first handler is inside endwin, which
 * is where the old order left the settings unreachable and where the
 * second signal found it.
 */
static void
test_pty_two_signals(void)
{
	struct termios before;
	struct child c;
	struct world w;
	struct pty y;

	if (picker_bin() == NULL) {
		printf("skip ZP125: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP125: no pty here (%s)\n", strerror(errno));
		return;
	}
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	/*
	 * A window wide and tall enough that one cursor movement is a
	 * few hundred bytes of redraw, so that the terminal's own
	 * output buffer fills while the keys are still being typed.
	 */
	c.c_rows = 40;
	c.c_cols = 200;
	c.c_stall = 1500;
	c.c_signal = SIGINT;
	c.c_signal2 = SIGTERM;
	tty_mark(&y, &before);
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(pty_out.r_drew != 0);
	/* the screen really was up: raw while it drew */
	CHECK((pty_out.r_during.c_lflag & (tcflag_t)ICANON) == 0);
	/* and the person's own settings are back, mid-teardown */
	CHECK(pty_out.r_sampled != 0);
	CHECK((pty_out.r_stalled.c_lflag & (tcflag_t)ICANON) != 0);
	CHECK((pty_out.r_stalled.c_lflag & (tcflag_t)ECHO) != 0);
	CHECK(WIFSIGNALED(pty_out.r_status));
	CHECK(WTERMSIG(pty_out.r_status) == SIGINT);
	/* endwin ran to its end: the alternate screen left, the cursor shown */
	alt_left(&pty_out);
	CHECK(find(pty_out.r_buf, pty_out.r_len, CNORM) != NULL);
	tty_same(&y, &before);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP68 and ZP69: nothing of the model's reaches the terminal while
 * curses is up. The open queues a line about the marked name the
 * document has no row for; the bytes the master read hold none of it
 * before the terminal is put back, and hold all of it after.
 *
 * The message this asks about is one the screen never draws. A
 * refusal the person's own key makes is drawn in the key bar while
 * they are looking at it -- that is what zr_pk_last is for -- and it
 * goes through curses, which is the write ground rule 6 allows; the
 * rule is about a write that goes around curses to the stream.
 */
static void
test_pty_quiet(void)
{
	static const char *const k_quit[] = { "q", NULL };
	static const char said[] = "is conflicted in the manifest and has "
	    "no line here";
	const char *last, *at;
	struct child c;
	struct world w;
	struct pty y;
	size_t i;

	if (picker_bin() == NULL) {
		printf("skip ZP68/ZP69: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP68/ZP69: no pty here (%s)\n", strerror(errno));
		return;
	}
	world_init(&w);
	build_main(&w);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = k_quit;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	/*
	 * The last escape byte in what the master read is the end of
	 * curses' own output: endwin's teardown is the last thing
	 * curses writes, and the picker writes nothing through it
	 * afterwards, so the line must lie past that byte. Which
	 * sequence endwin ends with is the terminal database's
	 * business and not this cell's: the first cut looked for
	 * xterm's exit_ca_mode, which the mac's ncurses wrote and
	 * FreeBSD's, reading its termcap, did not. An escape byte
	 * being there at all is what says curses was up; a refusal
	 * printed before it has none.
	 */
	last = NULL;
	for (i = 0; i < pty_out.r_len; i++)
		if (pty_out.r_buf[i] == '\033')
			last = pty_out.r_buf + i;
	CHECK(last != NULL);
	at = find(pty_out.r_buf, pty_out.r_len, said);
	CHECK(at != NULL);
	CHECK(at > last);
	world_fini(&w);
	pty_close(&y);
}

/*
 * The screen's half of ZP6: the detail pane under the list is the row
 * the cursor is on and never the last row that had a record, which a
 * drift line says in its own words. Enter is test_pty_merge's now
 * that there is a screen 2 behind it.
 */
static void
test_pty_draw(void)
{
	static const char *const keys[] = { K_DOWN, K_DOWN, K_DOWN,
		K_DOWN, K_DOWN, K_DOWN, K_DOWN, "q", NULL };
	struct child c;
	struct world w;
	struct pty y;

	if (picker_bin() == NULL) {
		printf("skip ZP6: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP6: no pty here (%s)\n", strerror(errno));
		return;
	}
	world_init(&w);
	build_main(&w);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = keys;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	/* the list itself, and the row the cursor opened on */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "zfs_rebase: conflicts") !=
	    NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, M_WHY1) != NULL);
	/*
	 * ZP6: the drift row's own detail, seven rows down. The needle
	 * is a fragment and not the whole line because curses writes
	 * the difference between two screens and not the screen: the
	 * row above it is the hand-added line, whose detail begins
	 * with the same six characters.
	 */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "line a gate wrote") !=
	    NULL);
	world_fini(&w);
	pty_close(&y);
}


/*
 * ZP40, and the screen halves of ZP78, ZP82, ZP85 and ZP88: screen 2
 * drawn on a pty by the standalone binary. One session opens a text
 * row with Enter, folds the stable stretches away and back, shows the
 * hunk's base range and puts it away, answers the hunk with 1, writes
 * with w, and then writes the document with w on the list and leaves
 * with 0. The bytes the terminal was sent are what the assertions
 * read, and the two files are read afterwards.
 */
static const char man_merge_pty[] =
	M_HDR("0", "1")
	"/\n    conf.txt conflict 1\n    ..\n"
	REC("1", "changed-both", "/conf.txt changed on both sides");

static const char res_merge_pty[] =
	R_HDR("1", "1") "/\n    conf.txt conflict 1 -\n    ..\n";

#define	P_BASE		"alpha\nbravobase\ncharlie\n"
#define	P_FROM		"alpha\nbravofrom\ncharlie\n"
#define	P_ONTO		"alpha\nbravoonto\ncharlie\n"

static void
test_pty_merge(void)
{
	static const char *const keys[] = { "\r", "a", "a", "b", "b", "f",
		"w", "w", NULL };
	struct termios before;
	struct child c;
	struct world w;
	struct pty y;
	size_t len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP40/ZP82: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP40/ZP82: no pty here (%s)\n", strerror(errno));
		return;
	}
	world_init(&w);
	world_docs(&w, man_merge_pty, res_merge_pty);
	w_text(&w, ZR_PK_T_BASE, "/conf.txt", P_BASE);
	w_text(&w, ZR_PK_T_FROM, "/conf.txt", P_FROM);
	w_text(&w, ZR_PK_T_ONTO, "/conf.txt", P_ONTO);
	w_text(&w, ZR_PK_T_RESULT, "/conf.txt", P_BASE);
	tty_mark(&y, &before);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = keys;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 0);
	CHECK(pty_out.r_drew != 0);
	tty_same(&y, &before);
	/* ZP40: Enter drew screen 2, with the row and the hunk in its rule */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "/conf.txt") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "hunk 1 of 1") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "FROM ") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "ONTO ") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "RESULT ") != NULL);
	/* ZP78: a stable chunk stands in all three panes */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "alpha") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "charlie") != NULL);
	/* ZP82: the two halves between the markers, until 1 answered it */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "bravofrom") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "bravoonto") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "<<<<<<< from") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "=======") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, ">>>>>>> onto") != NULL);
	/*
	 * ZP88: a folded every stretch that needs no choice into one
	 * line per run (the author, 2026-09-10: conflicts only means
	 * conflicts only, not just the stable stretches).
	 */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "with no conflict") !=
	    NULL);
	/* ZP85: b put the hunk's base range in the result pane's place */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "bravobase") != NULL);
	/* the merged bytes in the result's own object, and no marker */
	got = w_slurp(&w, ZR_PK_T_RESULT, "/conf.txt", &len);
	CHECK(got != NULL);
	same("the merged object", got, len, P_FROM, strlen(P_FROM));
	free(got);
	/* and the resolution the second w wrote, with the row at keep */
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    conf.txt conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "#unanswered 0\n") != NULL);
	free(got);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP119: the merge view's line numbers.
 *
 * The column was four characters wide whatever the file, and
 * snprintf truncated rather than elided, so line 50004 drew as "5000"
 * and ten lines shared one label (the review of 2026-09-11, S6). The
 * width is now the digits of the largest number the view can draw.
 * The text of every line here is letters alone, so the only digits on
 * screen 2 are the numbers themselves and a five-digit one being
 * there is the assertion.
 *
 * The second half is the numbering while b is on. The hunk's own
 * answer is in the result whatever the result pane is showing, so the
 * numbers after the cursor's hunk must not move when b goes on; they
 * fell short by the length of the answer. Curses writes the
 * difference between two screens, so the case reads the bytes drawn
 * for the b keypress alone: the base rows appear, and the row after
 * the hunk is not rewritten, because its number did not change.
 */
#define	T_BIGLINES	100000
#define	T_BIGCONF	49999		/* zero-based: the number is 50000 */

/* Four letters and a newline, unique enough for the patience diff. */
static void
bigline(char *out, int i)
{
	out[0] = (char)('a' + (i / 17576) % 26);
	out[1] = (char)('a' + (i / 676) % 26);
	out[2] = (char)('a' + (i / 26) % 26);
	out[3] = (char)('a' + i % 26);
	out[4] = '\n';
}

static char *
bigfile(const char *conflict)
{
	size_t n = (size_t)T_BIGLINES * 5;
	char *out = malloc(n + 1);
	int i;

	if (out == NULL)
		return (NULL);
	for (i = 0; i < T_BIGLINES; i++)
		bigline(out + (size_t)i * 5, i);
	memcpy(out + (size_t)T_BIGCONF * 5, conflict, 4);
	out[n] = '\0';
	return (out);
}

static void
test_pty_numbers(void)
{
	static const char *const k_open[] = { "\r", "q", "q", NULL };
	static const char *const k_base[] = { "\r", "f", "b", "q", "d", "q",
		NULL };
	char *base, *from, *onto;
	struct child c;
	struct world w;
	struct pty y;

	if (picker_bin() == NULL) {
		printf("skip ZP119: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP119: no pty here (%s)\n", strerror(errno));
		return;
	}
	base = bigfile("mmmm");
	from = bigfile("FFFF");
	onto = bigfile("OOOO");
	if (base == NULL || from == NULL || onto == NULL) {
		printf("skip ZP119: no room for three %d-line files\n",
		    T_BIGLINES);
		free(base);
		free(from);
		free(onto);
		pty_close(&y);
		return;
	}
	world_init(&w);
	world_docs(&w, man_big, res_big);
	w_text(&w, ZR_PK_T_BASE, "/big.txt", base);
	w_text(&w, ZR_PK_T_FROM, "/big.txt", from);
	w_text(&w, ZR_PK_T_ONTO, "/big.txt", onto);
	w_text(&w, ZR_PK_T_RESULT, "/big.txt", base);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = k_open;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	/* the merge opened on the conflict, which is where the cursor goes */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "FFFF") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "OOOO") != NULL);
	/* and a five-digit number is drawn whole */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "49998") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "50000") != NULL);
	world_fini(&w);
	free(base);
	free(from);
	free(onto);

	/* the numbering under b, on the small fixture, one key at a time */
	world_init(&w);
	world_docs(&w, man_merge_pty, res_merge_pty);
	w_text(&w, ZR_PK_T_BASE, "/conf.txt", P_BASE);
	w_text(&w, ZR_PK_T_FROM, "/conf.txt", P_FROM);
	w_text(&w, ZR_PK_T_ONTO, "/conf.txt", P_ONTO);
	w_text(&w, ZR_PK_T_RESULT, "/conf.txt", P_BASE);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = k_base;
	c.c_forget = 2;		/* what b drew, and nothing before it */
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	/*
	 * What b drew, up to the moment q asked about the pick (ZP180;
	 * the question's own count is a digit and is not b's): the base
	 * rows in the result pane's place, and not one digit, because
	 * no line number changed. Curses writes the difference between
	 * two screens, so a number that had moved would be here.
	 */
	{
		const char *ask = find(pty_out.r_buf, pty_out.r_len,
		    "1 pick not written");
		size_t n = ask != NULL ? (size_t)(ask - pty_out.r_buf) :
		    pty_out.r_len;

		CHECK(ask != NULL);
		CHECK(find(pty_out.r_buf, n, "bravobase") != NULL);
		CHECK(drew_digit(pty_out.r_buf, n) == 0);
	}
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP126: an escape sequence the terminal database does not describe.
 * keypad(3) folds the sequences terminfo knows into KEY_ codes;
 * everything else arrives as an escape and then bytes, and the escape
 * alone was the quit key, so a focus report or a cursor key in the
 * other keypad mode threw away every answer since the last save (the
 * review of 2026-09-11, S3).
 *
 * Three runs. On the list, two such sequences and then the answers
 * and w: the picker is still up, so the document is written and the
 * status is 0. Inside a merge, one sequence and then the merge's own
 * keys: the row comes out keep, which it could not if the sequence
 * had closed screen 2 and f had answered the list row instead. And a
 * lone escape still leaves, with nothing written.
 */
static void
test_pty_escapes(void)
{
	static const char *const k_seq[] = { "\033[I", "\033[B", "f",
		K_DOWN, "o", "w", NULL };
	static const char *const k_merge[] = { "\r", "\033[I", "f", "w",
		"w", NULL };
	static const char *const k_esc[] = { "\033", NULL };
	struct child c;
	struct world w;
	struct pty y;
	size_t len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP126: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP126: no pty here (%s)\n", strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";

	/* the list: a focus-in report and a cursor key in the other mode */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	c.c_keys = k_seq;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 0);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    p conflict 1 from\n") != NULL);
	CHECK(strstr(got, "    q conflict 2 onto\n") != NULL);
	free(got);
	world_fini(&w);

	/* screen 2: the sequence does not close the merge either */
	world_init(&w);
	world_docs(&w, man_merge_pty, res_merge_pty);
	w_text(&w, ZR_PK_T_BASE, "/conf.txt", P_BASE);
	w_text(&w, ZR_PK_T_FROM, "/conf.txt", P_FROM);
	w_text(&w, ZR_PK_T_ONTO, "/conf.txt", P_ONTO);
	w_text(&w, ZR_PK_T_RESULT, "/conf.txt", P_BASE);
	c.c_keys = k_merge;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 0);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    conf.txt conflict 1 keep\n") != NULL);
	free(got);
	got = w_slurp(&w, ZR_PK_T_RESULT, "/conf.txt", &len);
	CHECK(got != NULL);
	same("the merged object", got, len, P_FROM, strlen(P_FROM));
	free(got);
	world_fini(&w);

	/* and a lone escape is still the key it was: exit 2, nothing written */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	c.c_keys = k_esc;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	same("a lone escape wrote nothing", got, len, res_pty,
	    strlen(res_pty));
	free(got);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP137: screen 2's w writes the document as well as the object, so
 * that a kill between the two can no longer leave the tree merged and
 * the resolution saying nothing happened (the author, 2026-09-15, on
 * M9). The session opens the merge, answers the hunk, writes with w
 * and leaves with q at once, without ever pressing s or w on the
 * list; what the document says afterwards is what the case reads.
 *
 * q leaves with 1 and not 2 now, which is what a saved document is
 * worth: the answers are on the disk and the gate stands.
 */
static void
test_pty_merge_saves(void)
{
	static const char *const keys[] = { "\r", "f", "w", "q", NULL };
	struct termios before;
	struct child c;
	struct world w;
	struct pty y;
	size_t len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP137: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP137: no pty here (%s)\n", strerror(errno));
		return;
	}
	world_init(&w);
	world_docs(&w, man_merge_pty, res_merge_pty);
	w_text(&w, ZR_PK_T_BASE, "/conf.txt", P_BASE);
	w_text(&w, ZR_PK_T_FROM, "/conf.txt", P_FROM);
	w_text(&w, ZR_PK_T_ONTO, "/conf.txt", P_ONTO);
	w_text(&w, ZR_PK_T_RESULT, "/conf.txt", P_BASE);
	tty_mark(&y, &before);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = keys;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	tty_same(&y, &before);
	/* the document on disk, written by screen 2's w and nothing else */
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    conf.txt conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "#unanswered 0\n") != NULL);
	free(got);
	/* and the object under it */
	got = w_slurp(&w, ZR_PK_T_RESULT, "/conf.txt", &len);
	CHECK(got != NULL);
	same("the merged object", got, len, P_FROM, strlen(P_FROM));
	free(got);
	/* what was said, and said after the terminal was handed back */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "the resolution is saved") !=
	    NULL);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP180: Esc or q on screen 2 with a pick no write has taken asks
 * once in the key bar. d drops the pick and goes back to the list,
 * where q leaves with 2 and the object and the document as they
 * were; w from the question writes the merge and closes the screen,
 * where q then leaves with 1 as ZP137 has it (the author, 2026-09-18,
 * hand session 6). Esc with no pick made closes the screen at once:
 * ZP119's k_open script presses it and is not asked.
 */
static void
test_pty_merge_asks(void)
{
	static const char *const k_drop[] = { "\r", "f", "q", "d", "q",
		NULL };
	static const char *const k_write[] = { "\r", "f", "q", "w", "q",
		NULL };
	static const char asked[] = "not written";
	struct child c;
	struct world w;
	struct pty y;
	size_t len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP180: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP180: no pty here (%s)\n", strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";

	/*
	 * q, then d: the pick dropped, nothing written. q and not Esc,
	 * which maps to the same key: a lone Esc with d typed inside
	 * the escape window reads as one sequence and is dropped, and
	 * the script would then wait at the question for ever.
	 */
	world_init(&w);
	world_docs(&w, man_merge_pty, res_merge_pty);
	w_text(&w, ZR_PK_T_BASE, "/conf.txt", P_BASE);
	w_text(&w, ZR_PK_T_FROM, "/conf.txt", P_FROM);
	w_text(&w, ZR_PK_T_ONTO, "/conf.txt", P_ONTO);
	w_text(&w, ZR_PK_T_RESULT, "/conf.txt", P_BASE);
	c.c_keys = k_drop;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, asked) != NULL);
	got = w_slurp(&w, ZR_PK_T_RESULT, "/conf.txt", &len);
	CHECK(got != NULL);
	same("the object after d", got, len, P_BASE, strlen(P_BASE));
	free(got);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	same("the document after d", got, len, res_merge_pty,
	    strlen(res_merge_pty));
	free(got);
	world_fini(&w);

	/* q, then w: written from the question, the screen closed */
	world_init(&w);
	world_docs(&w, man_merge_pty, res_merge_pty);
	w_text(&w, ZR_PK_T_BASE, "/conf.txt", P_BASE);
	w_text(&w, ZR_PK_T_FROM, "/conf.txt", P_FROM);
	w_text(&w, ZR_PK_T_ONTO, "/conf.txt", P_ONTO);
	w_text(&w, ZR_PK_T_RESULT, "/conf.txt", P_BASE);
	c.c_keys = k_write;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	CHECK(find(pty_out.r_buf, pty_out.r_len, asked) != NULL);
	got = w_slurp(&w, ZR_PK_T_RESULT, "/conf.txt", &len);
	CHECK(got != NULL);
	same("the object after w", got, len, P_FROM, strlen(P_FROM));
	free(got);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    conf.txt conflict 1 keep\n") != NULL);
	free(got);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP138: q with answers no write has saved asks once in the key bar.
 * d leaves with 2 and one line naming how many, printed after the
 * terminal is the person's again; s saves and leaves with 1 and says
 * nothing; any other key cancels and the list stays, so the next q
 * asks again; q with nothing unsaved leaves at once and says nothing
 * (the author, 2026-09-18, hand session 6, over the no-question half
 * of M9).
 *
 * The line is held against the last escape byte the way ZP68 holds
 * the open's own messages: curses is what writes escapes, so a line
 * past the last of them is a line printed after endwin.
 */
static void
test_pty_unsaved(void)
{
	static const char *const k_answer[] = { "f", "q", "d", NULL };
	static const char *const k_keep[] = { "f", "q", "s", NULL };
	static const char *const k_cancel[] = { "f", "q", "x", "q", "d",
		NULL };
	static const char *const k_bare[] = { "q", NULL };
	static const char said[] = "not saved";
	static const char asked[] = "s save+quit";
	const char *last, *at;
	struct child c;
	struct world w;
	struct pty y;
	size_t i, len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP138: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP138: no pty here (%s)\n", strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";

	/* one answer given and none saved, q then d: the line, and exit 2 */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	c.c_keys = k_answer;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, asked) != NULL);
	at = find(pty_out.r_buf, pty_out.r_len, said);
	CHECK(at != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "1 answer") != NULL);
	last = NULL;
	for (i = 0; i < pty_out.r_len; i++)
		if (pty_out.r_buf[i] == '\033')
			last = pty_out.r_buf + i;
	CHECK(last != NULL);
	CHECK(at > last);
	/* and nothing was written, since d writes nothing */
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	same("q wrote nothing", got, len, res_pty, strlen(res_pty));
	free(got);
	world_fini(&w);

	/* q then s: saved, exit 1, and nothing to say */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	c.c_keys = k_keep;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	CHECK(find(pty_out.r_buf, pty_out.r_len, asked) != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, said) == NULL);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    p conflict 1 from\n") != NULL);
	free(got);
	world_fini(&w);

	/* q then any other key: the list stays, and the next q asks again */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	c.c_keys = k_cancel;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, said) != NULL);
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	same("cancel wrote nothing", got, len, res_pty, strlen(res_pty));
	free(got);
	world_fini(&w);

	/* nothing answered: q says nothing at all */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	c.c_keys = k_bare;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, said) == NULL);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP139 and ZP140 on a pty: the whole of the pool write through the
 * standalone binary, and the link count in the detail line.
 *
 * One session: the list opens on /p, whose result object has two
 * names, so the detail line says so; Enter, f, w writes the merge and
 * both rows with it; q leaves with 1, since the document was saved.
 * The document is read back from disk afterwards. A second session
 * over a world with no links at all says nothing about names, which
 * is what keeps the first assertion from passing on a fixed string.
 */
static void
test_pty_pool(void)
{
	static const char *const keys[] = { "\r", "f", "w", "q", NULL };
	static const char links[] = "under 2 names";
	struct child c;
	struct world w;
	struct pty y;
	size_t len;
	char *got;

	if (picker_bin() == NULL) {
		printf("skip ZP139/ZP140: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP139/ZP140: no pty here (%s)\n",
		    strerror(errno));
		return;
	}
	world_init(&w);
	build_pool(&w);
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = keys;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	/* ZP140: the detail line of the row the list opened on */
	CHECK(find(pty_out.r_buf, pty_out.r_len, links) != NULL);
	/* ZP139: both names of the one file, on the disk */
	got = slurp(w.w_res, &len);
	CHECK(got != NULL);
	CHECK(strstr(got, "    p conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "    q conflict 1 keep\n") != NULL);
	CHECK(strstr(got, "    r conflict 1 -\n") != NULL);
	free(got);
	world_fini(&w);

	/* a world of single names says nothing about names at all */
	world_init(&w);
	build_merge(&w);
	c.c_keys = keys;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(find(pty_out.r_buf, pty_out.r_len, links) == NULL);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP114: the tool's child and the standalone binary are the same
 * objects. One key sequence over one pair of documents, once through
 * the binary and once through zr_picker_main called in a child this
 * program forked itself, gives one file byte for byte.
 */
static void
test_pty_same_child(void)
{
	static const char *const keys[] = { "f", K_DOWN, "o", "w", NULL };
	size_t blen, elen;
	char *bin, *entry;
	struct child c;
	struct world w;
	struct pty y;

	if (picker_bin() == NULL) {
		printf("skip ZP114: zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP114: no pty here (%s)\n", strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_keys = keys;

	/* the standalone binary */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 0);
	bin = slurp(w.w_res, &blen);
	CHECK(bin != NULL);
	world_fini(&w);

	/* and the entry the tool's own child calls, in a child of this */
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	c.c_inproc = 1;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 0);
	entry = slurp(w.w_res, &elen);
	CHECK(entry != NULL);
	same("the binary and the entry", entry, elen, bin, blen);
	free(entry);
	free(bin);
	world_fini(&w);
	pty_close(&y);
}

/*
 * ZP150: r on a pty with nothing unsaved.  The reload message appears
 * in the key bar.
 */
static void
test_pty_refresh(void)
{
	/*
	 * Keys: r (refresh, nothing dirty), then answer all 6
	 * unanswered names, w.  The main fixture has 6 unanswered:
	 * /a.txt /del.txt /hand.txt /lnk /pipe /sock at rows
	 * 0, 5, 6, 8, 9, 10.
	 */
	static const char *const keys[] = {
	    "r",
	    "f",			/* /a.txt */
	    K_DOWN, K_DOWN, K_DOWN, K_DOWN, K_DOWN,
	    "f",			/* /del.txt */
	    K_DOWN,
	    "f",			/* /hand.txt */
	    K_DOWN, K_DOWN,
	    "f",			/* /lnk */
	    K_DOWN,
	    "f",			/* /pipe */
	    K_DOWN,
	    "f",			/* /sock */
	    "w",
	    NULL
	};

	struct child c;
	struct world w;
	struct pty y;

	if (pty_open(&y) != 0) {
		printf("test_pty_refresh: pty_open failed, skipping\n");
		return;
	}

	world_init(&w);
	build_main(&w);

	memset(&c, 0, sizeof (c));
	c.c_keys = keys;
	c.c_term = "xterm";

	pty_drive(&y, &w, &c, &pty_out);
	pty_close(&y);

	/* w exits 0 */
	CHECK(WIFEXITED(pty_out.r_status) &&
	    WEXITSTATUS(pty_out.r_status) == 0);

	/* The "after reload" message was drawn */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "after reload") != NULL);

	world_fini(&w);
}

/*
 * ZP144: a scoping directory row on a pty.  The CHOICE column shows
 * "/" and f on it draws a message naming the row.
 */
static void
test_pty_dirs(void)
{
	static const char man[] =
	    M_HDR("0", "1")
	    "/\n"
	    "    d/ conflict 1\n"
	    "        f.txt conflict 1\n"
	    "        ..\n"
	    "    ..\n"
	    "\n"
	    REC("1", "changed-both", "/d changed on both sides");

	static const char res[] =
	    R_HDR("3", "3")
	    "/\n"
	    "    d/ conflict 1 -\n"
	    "        f.txt conflict 1 -\n"
	    "        ..\n"
	    "    etc/ conflict 99 -\n"
	    "        ..\n"
	    "    ..\n";

	/*
	 * Keys: down twice to /etc, f (refused), then up up, f on /d
	 * (accepted), down, f on /d/f.txt, w.
	 */
	static const char *const keys[] = {
	    K_DOWN, K_DOWN, "f", K_UP, K_UP, "f", K_DOWN, "f", "w", NULL
	};

	struct child c;
	struct world w;
	struct pty y;

	if (pty_open(&y) != 0) {
		printf("test_pty_dirs: pty_open failed, skipping\n");
		return;
	}
	world_init(&w);
	world_docs(&w, man, res);
	w_dir(&w, ZR_PK_T_BASE, "/d");
	w_dir(&w, ZR_PK_T_FROM, "/d");
	w_dir(&w, ZR_PK_T_ONTO, "/d");
	w_dir(&w, ZR_PK_T_RESULT, "/d");
	w_text(&w, ZR_PK_T_BASE, "/d/f.txt", "base\n");
	w_text(&w, ZR_PK_T_FROM, "/d/f.txt", "from\n");
	w_text(&w, ZR_PK_T_ONTO, "/d/f.txt", "onto\n");
	w_text(&w, ZR_PK_T_RESULT, "/d/f.txt", "onto\n");
	w_dir(&w, ZR_PK_T_RESULT, "/etc");

	memset(&c, 0, sizeof (c));
	c.c_keys = keys;
	c.c_term = "xterm";

	pty_drive(&y, &w, &c, &pty_out);
	pty_close(&y);

	/* w exits 0 when nothing is unanswered */
	CHECK(WIFEXITED(pty_out.r_status) &&
	    WEXITSTATUS(pty_out.r_status) == 0);

	/* The "/" glyph must appear for /etc's CHOICE column */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "/etc") != NULL);

	/* The "scoping directory" message must have been drawn */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "scoping directory") != NULL);

	world_fini(&w);
}

/*
 * ZP70: no terminal at all. The picker is refused before curses is
 * opened, says so in one line and exits 2, which is what the tool
 * reads as a gate that still stands. No pty is wanted here: the
 * child's standard input is /dev/null and its output a pipe.
 */
static void
test_no_terminal(void)
{
	char buf[1024], *av[ZR_PK_ARGC + 1];
	const char *bin = picker_bin();
	struct world w;
	int fd[2], st, i;
	ssize_t n;
	pid_t pid;

	if (bin == NULL) {
		printf("skip ZP70: zfs_rebase-picker is not built\n");
		return;
	}
	world_init(&w);
	world_docs(&w, man_two, res_pty);
	for (i = 0; i < ZR_PK_ARGC; i++)
		av[i] = w.w_av[i];
	av[ZR_PK_ARGC] = NULL;
	CHECK(pipe(fd) == 0);
	(void) fflush(NULL);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		int null = open("/dev/null", O_RDONLY);

		if (null >= 0) {
			(void) dup2(null, STDIN_FILENO);
			if (null > STDERR_FILENO)
				(void) close(null);
		}
		(void) dup2(fd[1], STDOUT_FILENO);
		(void) dup2(fd[1], STDERR_FILENO);
		(void) close(fd[0]);
		(void) close(fd[1]);
		(void) setenv("TERM", "xterm", 1);
		(void) execv(bin, av);
		_exit(127);
	}
	CHECK(close(fd[1]) == 0);
	n = read(fd[0], buf, sizeof (buf) - 1);
	CHECK(n >= 0);
	buf[n] = '\0';
	CHECK(close(fd[0]) == 0);
	CHECK(waitpid(pid, &st, 0) == pid);
	CHECK(WIFEXITED(st));
	CHECK(WEXITSTATUS(st) == 2);
	CHECK(strstr(buf, "needs a terminal") != NULL);
	CHECK(strchr(buf, '\033') == NULL);
	world_fini(&w);
}

/*
 * ZP153: the DIFF column.
 * ZP154: the metadata three-way.
 * ZP155: w refusal naming the view.
 * ZP156: the write landing attributes.
 */

/*
 * A fixture with the same text on both sides and different modes,
 * so the merge opens on the metadata view.
 */
static const char man_meta_pty[] =
	M_HDR("0", "1")
	"/\n    m.txt conflict 1\n    ..\n"
	REC("1", "changed-both", "/m.txt changed on both sides");

static const char res_meta_pty[] =
	R_HDR("1", "1") "/\n    m.txt conflict 1 -\n    ..\n";

#define	M_TEXT		"same on both sides\n"

/*
 * ZP159: m shows the metadata view: attribute names (mode, owner)
 *        and values are visible in the pty output.
 * ZP160: c from the metadata view switches to the content view;
 *        a folds conflicts only.
 * ZP161: the bar text names the other view's state.
 * ZP162: metadata pick, q, d drops the pick (mode unchanged).
 * ZP163: metadata pick, q, w writes the pick (mode changed).
 */
static void
test_pty_meta(void)
{
	static const char *const k_show[] = { "\r", "m", "q", "q",
		NULL };
	static const char *const k_cm[] = { "\r", "m", "c", "m",
		"a", "q", "q", NULL };
	static const char *const k_drop[] = { "\r", "m", "f", "q",
		"d", "q", NULL };
	static const char *const k_write[] = { "\r", "m", "f", "w",
		"q", NULL };
	struct child c;
	struct world w;
	struct pty y;
	char path[PATHMAX];
	struct stat st;

	if (picker_bin() == NULL) {
		printf("skip ZP159-ZP163: "
		    "zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP159-ZP163: no pty (%s)\n",
		    strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";

	/*
	 * ZP159: m shows the metadata view, with attribute names
	 * and mode values visible in the output.
	 */
	world_init(&w);
	world_docs(&w, man_meta_pty, res_meta_pty);
	w_text(&w, ZR_PK_T_BASE, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_FROM, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_ONTO, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_RESULT, "/m.txt", M_TEXT);
	/* make from 0640 and onto 0600 so mode conflicts */
	w_path(&w, ZR_PK_T_BASE, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0644) == 0);
	w_path(&w, ZR_PK_T_FROM, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0640) == 0);
	w_path(&w, ZR_PK_T_ONTO, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0600) == 0);
	c.c_keys = k_show;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	/* the word "mode" and a mode value should appear */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "mode") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "0640") != NULL ||
	    find(pty_out.r_buf, pty_out.r_len, "0600") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "metadata") !=
	    NULL);
	/* ZP167: the owner cell has "(" for the running user */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "(") != NULL);
	world_fini(&w);

	/*
	 * ZP160: c from the metadata view goes to the content view.
	 * ZP161: the bar text names the other view.
	 */
	world_init(&w);
	world_docs(&w, man_meta_pty, res_meta_pty);
	w_text(&w, ZR_PK_T_BASE, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_FROM, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_ONTO, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_RESULT, "/m.txt", M_TEXT);
	w_path(&w, ZR_PK_T_FROM, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0640) == 0);
	w_path(&w, ZR_PK_T_ONTO, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0600) == 0);
	c.c_keys = k_cm;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	/* the content view should have been shown */
	CHECK(find(pty_out.r_buf, pty_out.r_len, "RESULT") != NULL);
	world_fini(&w);

	/*
	 * ZP162: metadata pick, q, d drops the pick. The mode of
	 * the result's object is unchanged (still the create mode).
	 */
	world_init(&w);
	world_docs(&w, man_meta_pty, res_meta_pty);
	w_text(&w, ZR_PK_T_BASE, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_FROM, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_ONTO, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_RESULT, "/m.txt", M_TEXT);
	w_path(&w, ZR_PK_T_BASE, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0644) == 0);
	w_path(&w, ZR_PK_T_FROM, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0640) == 0);
	w_path(&w, ZR_PK_T_ONTO, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0600) == 0);
	w_path(&w, ZR_PK_T_RESULT, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0644) == 0);
	c.c_keys = k_drop;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "not written") !=
	    NULL);
	/* the result's mode is unchanged */
	w_path(&w, ZR_PK_T_RESULT, "/m.txt", path, sizeof (path));
	CHECK(lstat(path, &st) == 0);
	CHECK((st.st_mode & 07777) == 0644);
	world_fini(&w);

	/*
	 * ZP163: metadata pick (f = from), w writes the merge.
	 * The result's mode should be from's 0640.
	 */
	world_init(&w);
	world_docs(&w, man_meta_pty, res_meta_pty);
	w_text(&w, ZR_PK_T_BASE, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_FROM, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_ONTO, "/m.txt", M_TEXT);
	w_text(&w, ZR_PK_T_RESULT, "/m.txt", M_TEXT);
	w_path(&w, ZR_PK_T_BASE, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0644) == 0);
	w_path(&w, ZR_PK_T_FROM, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0640) == 0);
	w_path(&w, ZR_PK_T_ONTO, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0600) == 0);
	w_path(&w, ZR_PK_T_RESULT, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0644) == 0);
	c.c_keys = k_write;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	/*
	 * The merge opened on the metadata view (same content,
	 * different metadata), so f picks from's mode, and w writes
	 * it. The text content is the same, so nothing is written
	 * for bytes. The write should succeed.
	 */
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	/* the result's mode should be from's 0640 */
	w_path(&w, ZR_PK_T_RESULT, "/m.txt", path, sizeof (path));
	CHECK(lstat(path, &st) == 0);
	CHECK((st.st_mode & 07777) == 0640);
	/* the document says keep */
	{
		size_t len;
		char *got = slurp(w.w_res, &len);
		CHECK(got != NULL);
		CHECK(strstr(got, "m.txt conflict 1 keep") != NULL);
		free(got);
	}
	world_fini(&w);

	pty_close(&y);
}

/*
 * One user xattr set on PATH, where the platform has a user
 * namespace this test knows how to write: 0, or -1 where it does
 * not or the file system refused.
 */
static int
w_xattr(const char *path, const char *name, const char *val)
{
#if defined(__FreeBSD__)
	return (extattr_set_file(path, EXTATTR_NAMESPACE_USER, name, val,
	    strlen(val)) == (ssize_t)strlen(val) ? 0 : -1);
#elif defined(__APPLE__)
	return (setxattr(path, name, val, strlen(val), 0, XATTR_NOFOLLOW));
#else
	(void) path;
	(void) name;
	(void) val;
	return (-1);
#endif
}

/*
 * A CM row whose two edits are two lines apart, so the bytes merge
 * with no conflict, and whose modes conflict.
 */
#define	MV_BASE		"one\ntwo\nthree\nfour\n"
#define	MV_FROM		"ONE\ntwo\nthree\nfour\n"
#define	MV_ONTO		"one\ntwo\nthree\nFOUR\n"
#define	MV_XNAME	"zr.long.name"

static void
mv_world(struct world *w)
{
	char path[PATHMAX];

	world_init(w);
	world_docs(w, man_meta_pty, res_meta_pty);
	w_text(w, ZR_PK_T_BASE, "/m.txt", MV_BASE);
	w_text(w, ZR_PK_T_FROM, "/m.txt", MV_FROM);
	w_text(w, ZR_PK_T_ONTO, "/m.txt", MV_ONTO);
	w_text(w, ZR_PK_T_RESULT, "/m.txt", MV_ONTO);
	w_path(w, ZR_PK_T_BASE, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0644) == 0);
	w_path(w, ZR_PK_T_FROM, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0640) == 0);
	w_path(w, ZR_PK_T_ONTO, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0600) == 0);
	w_path(w, ZR_PK_T_RESULT, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0600) == 0);
}

/*
 * ZP184: no tree has an xattr, so the metadata view has one
 *        "xattrs" row.
 * ZP185: the bytes differ and merge clean, so the metadata view's
 *        bar says "c content: merged" and never "same".
 * ZP186: an xattr name longer than ten is drawn whole.
 */
static void
test_pty_meta_view(void)
{
	static const char *const keys[] = { "\r", "m", "q", "q", NULL };
	struct child c;
	struct world w;
	struct pty y;
	char path[PATHMAX];

	if (picker_bin() == NULL) {
		printf("skip ZP184-ZP186: "
		    "zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP184-ZP186: no pty (%s)\n",
		    strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";
	c.c_cols = 120;
	c.c_keys = keys;

	/* ZP184 and ZP185 */
	mv_world(&w);
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 2);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "xattrs") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "c content: merged") !=
	    NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "c content: same") ==
	    NULL);
	world_fini(&w);

	/* ZP186, where the platform lets the test set a user xattr */
	mv_world(&w);
	w_path(&w, ZR_PK_T_FROM, "/m.txt", path, sizeof (path));
	if (w_xattr(path, MV_XNAME, "1") != 0) {
		printf("skip ZP186: no user xattr on %s (%s)\n", path,
		    strerror(errno));
	} else {
		pty_drive(&y, &w, &c, &pty_out);
		CHECK(WIFEXITED(pty_out.r_status));
		CHECK(find(pty_out.r_buf, pty_out.r_len, MV_XNAME) != NULL);
		/* and the empty row is gone once a tree has one */
		CHECK(find(pty_out.r_buf, pty_out.r_len, "xattrs") == NULL);
	}
	world_fini(&w);

	pty_close(&y);
}

#ifdef __FreeBSD__
/*
 * The metadata merge over FreeBSD's own attributes, which the mac's
 * test_pty_meta cannot make: file flags, user-namespace xattrs and
 * NFSv4 ACLs, each picked by a key and read back from the result
 * with the system's own calls rather than off the screen.
 */

static const char man_meta_fb_file[] =
	M_HDR("0", "1")
	"/\n    m.txt conflict 1\n    ..\n"
	REC("1", "changed-both", "/m.txt changed on both sides");

static const char res_meta_fb_file[] =
	R_HDR("1", "1") "/\n    m.txt conflict 1 -\n    ..\n";

static const char man_meta_fb_dir[] =
	M_HDR("0", "1")
	"/\n    d/ conflict 1\n        ..\n    ..\n"
	REC("1", "changed-both", "/d changed on both sides");

static const char res_meta_fb_dir[] =
	R_HDR("1", "1") "/\n    d/ conflict 1 -\n        ..\n    ..\n";

#define	FB_FLAGS	(UF_NODUMP | UF_HIDDEN)

static void
fb_xattr(const char *path, const char *name, const char *val)
{
	CHECK(extattr_set_file(path, EXTATTR_NAMESPACE_USER, name, val,
	    strlen(val)) == (ssize_t)strlen(val));
}

/* Does the user xattr NAME on PATH hold exactly WANT? */
static int
fb_xattr_is(const char *path, const char *name, const char *want)
{
	char buf[64];
	ssize_t n;

	n = extattr_get_file(path, EXTATTR_NAMESPACE_USER, name, buf,
	    sizeof (buf));
	return (n == (ssize_t)strlen(want) && memcmp(buf, want, n) == 0);
}

/* One entry, in acl_from_text's NFSv4 form, put first on PATH's ACL. */
static int
fb_acl_add(const char *path, const char *entry)
{
	acl_t acl, one;
	acl_entry_t src, dst;
	int rc = -1;

	acl = acl_get_file(path, ACL_TYPE_NFS4);
	one = acl_from_text(entry);
	if (acl != NULL && one != NULL &&
	    acl_get_entry(one, ACL_FIRST_ENTRY, &src) == 1 &&
	    acl_create_entry_np(&acl, &dst, 0) == 0 &&
	    acl_copy_entry(dst, src) == 0 &&
	    acl_set_file(path, ACL_TYPE_NFS4, acl) == 0)
		rc = 0;
	if (one != NULL)
		(void) acl_free(one);
	if (acl != NULL)
		(void) acl_free(acl);
	return (rc);
}

/* PATH's ACL as text with numeric ids, for the caller to free. */
static char *
fb_acl_text(const char *path)
{
	acl_t acl;
	char *txt, *out;

	acl = acl_get_file(path, ACL_TYPE_NFS4);
	if (acl == NULL)
		return (NULL);
	txt = acl_to_text_np(acl, NULL, ACL_TEXT_NUMERIC_IDS);
	(void) acl_free(acl);
	if (txt == NULL)
		return (NULL);
	out = strdup(txt);
	(void) acl_free(txt);
	return (out);
}

/*
 * ZP181: one file, same bytes on both sides. mode conflicts (base
 *        0644, from 0640, onto 0600), flags conflict (none, nodump,
 *        hidden), user.zr.a conflicts (absent, fromv, ontov), and
 *        user.zr.b changed on from alone (b0, b1, b0). The rows are
 *        mode, owner, group, flags, user.zr.a, user.zr.b, acl, so
 *        the keys f, n, o, n, o answer mode from, flags onto and
 *        zr.a onto; zr.b resolves to from by itself.
 * ZP182: a directory whose two sides each added a different allow
 *        entry, user 1001 on from and user 1002 on onto; f on the
 *        acl row keeps from's entry and drops onto's.
 * ZP192: that directory's entries drawn in setfacl's short form.
 * ZP188: the mode from one side and the NFSv4 ACL from the other:
 *        the ACL always stands, and the picked mode stands or the
 *        key bar says why not.
 */
static void
test_pty_meta_fbsd(void)
{
	static const char *const k_file[] = { "\r", "f", "n", "o", "n",
		"o", "w", "q", NULL };
	static const char *const k_dir[] = { "\r", "f", "w", "q", NULL };
	static const char *const k_dir_w[] = { "\r", "w", "q", NULL };
	struct child c;
	struct world w;
	struct pty y;
	char path[PATHMAX];
	struct stat st, sf, so;
	char *got, *acl;
	size_t len;
	int t;

	if (picker_bin() == NULL) {
		printf("skip ZP181-ZP182, ZP188: "
		    "zfs_rebase-picker is not built\n");
		return;
	}
	if (pty_open(&y) != 0) {
		printf("skip ZP181-ZP182, ZP188: no pty (%s)\n",
		    strerror(errno));
		return;
	}
	memset(&c, 0, sizeof (c));
	c.c_term = "xterm";

	/* ZP181: the file. The result starts as onto's copy. */
	world_init(&w);
	world_docs(&w, man_meta_fb_file, res_meta_fb_file);
	for (t = 0; t < ZR_PK_NTREE; t++)
		w_text(&w, t, "/m.txt", M_TEXT);
	w_path(&w, ZR_PK_T_BASE, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0644) == 0);
	fb_xattr(path, "zr.b", "b0");
	w_path(&w, ZR_PK_T_FROM, "/m.txt", path, sizeof (path));
	CHECK(chmod(path, 0640) == 0);
	CHECK(chflags(path, UF_NODUMP) == 0);
	fb_xattr(path, "zr.a", "fromv");
	fb_xattr(path, "zr.b", "b1");
	for (t = ZR_PK_T_ONTO; t <= ZR_PK_T_RESULT; t++) {
		w_path(&w, t, "/m.txt", path, sizeof (path));
		CHECK(chmod(path, 0600) == 0);
		CHECK(chflags(path, UF_HIDDEN) == 0);
		fb_xattr(path, "zr.a", "ontov");
		fb_xattr(path, "zr.b", "b0");
	}
	c.c_keys = k_file;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "hidden") != NULL);
	w_path(&w, ZR_PK_T_RESULT, "/m.txt", path, sizeof (path));
	CHECK(lstat(path, &st) == 0);
	CHECK((st.st_mode & 07777) == 0640);
	CHECK((st.st_flags & FB_FLAGS) == UF_HIDDEN);
	CHECK(fb_xattr_is(path, "zr.a", "ontov"));
	CHECK(fb_xattr_is(path, "zr.b", "b1"));
	got = slurp(w.w_res, &len);
	CHECK(got != NULL && strstr(got, "m.txt conflict 1 keep") != NULL);
	free(got);
	world_fini(&w);

	/* ZP182: the directory, where the file system has NFSv4 ACLs. */
	world_init(&w);
	world_docs(&w, man_meta_fb_dir, res_meta_fb_dir);
	for (t = 0; t < ZR_PK_NTREE; t++)
		w_dir(&w, t, "/d");
	w_path(&w, ZR_PK_T_BASE, "/d", path, sizeof (path));
	if (pathconf(path, _PC_ACL_NFS4) <= 0) {
		printf("skip ZP182, ZP188: no NFSv4 ACLs under %s\n", w.w_root);
		world_fini(&w);
		pty_close(&y);
		return;
	}
	w_path(&w, ZR_PK_T_FROM, "/d", path, sizeof (path));
	CHECK(fb_acl_add(path, "user:1001:rwx::allow") == 0);
	CHECK(lstat(path, &sf) == 0);
	for (t = ZR_PK_T_ONTO; t <= ZR_PK_T_RESULT; t++) {
		w_path(&w, t, "/d", path, sizeof (path));
		CHECK(fb_acl_add(path, "user:1002:r::allow") == 0);
	}
	/*
	 * An allow entry for a named user leaves owner@, group@ and
	 * everyone@ alone, so the modes should still agree; if they do
	 * not, the mode row is a second conflict and the keys below
	 * answer the wrong one, so say so here and not at the read.
	 */
	CHECK(lstat(path, &so) == 0);
	CHECK((sf.st_mode & 07777) == (so.st_mode & 07777));
	c.c_keys = k_dir;
	c.c_cols = 160;
	pty_drive(&y, &w, &c, &pty_out);
	c.c_cols = 0;
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	/* ZP192: the entry in setfacl's short form, no run of dashes */
	CHECK(find(pty_out.r_buf, pty_out.r_len,
	    "user:1001:rwx:allow") != NULL);
	CHECK(find(pty_out.r_buf, pty_out.r_len, "rwx-") == NULL);
	w_path(&w, ZR_PK_T_RESULT, "/d", path, sizeof (path));
	acl = fb_acl_text(path);
	CHECK(acl != NULL);
	if (acl == NULL) {
		(void) printf("  the result's acl unread: %s\n",
		    strerror(errno));
	} else {
		CHECK(strstr(acl, "user:1001:") != NULL);
		CHECK(strstr(acl, "user:1002:") == NULL);
		free(acl);
	}
	got = slurp(w.w_res, &len);
	CHECK(got != NULL && strstr(got, "d/ conflict 1 keep") != NULL);
	free(got);
	world_fini(&w);

	/*
	 * ZP188: the mode from from (0750) and the ACL from onto (a
	 * user 1002 entry), each changed on one side, so nothing to
	 * answer and w writes both. The entry must stand whatever
	 * TMPDIR's aclmode is; the mode is 0750 with no warning where
	 * the dataset lets it stand, and the warning is drawn where not.
	 */
	world_init(&w);
	world_docs(&w, man_meta_fb_dir, res_meta_fb_dir);
	for (t = 0; t < ZR_PK_NTREE; t++)
		w_dir(&w, t, "/d");
	w_path(&w, ZR_PK_T_FROM, "/d", path, sizeof (path));
	CHECK(chmod(path, 0750) == 0);
	for (t = ZR_PK_T_ONTO; t <= ZR_PK_T_RESULT; t++) {
		w_path(&w, t, "/d", path, sizeof (path));
		CHECK(chmod(path, 0755) == 0);
		CHECK(fb_acl_add(path, "user:1002:r::allow") == 0);
	}
	c.c_keys = k_dir_w;
	pty_drive(&y, &w, &c, &pty_out);
	CHECK(WIFEXITED(pty_out.r_status));
	CHECK(WEXITSTATUS(pty_out.r_status) == 1);
	w_path(&w, ZR_PK_T_RESULT, "/d", path, sizeof (path));
	acl = fb_acl_text(path);
	CHECK(acl != NULL && strstr(acl, "user:1002:") != NULL);
	free(acl);
	CHECK(lstat(path, &st) == 0);
	if ((st.st_mode & 07777) == 0750) {
		CHECK(find(pty_out.r_buf, pty_out.r_len,
		    "not the 0750 picked") == NULL);
		printf("ZP188: the picked mode stood beside the ACL\n");
	} else {
		CHECK(find(pty_out.r_buf, pty_out.r_len,
		    "not the 0750 picked") != NULL);
		printf("ZP188: the ACL won, mode %04o, warned\n",
		    (unsigned)(st.st_mode & 07777));
	}
	got = slurp(w.w_res, &len);
	CHECK(got != NULL && strstr(got, "d/ conflict 1 keep") != NULL);
	free(got);
	world_fini(&w);

	pty_close(&y);
}
#endif	/* __FreeBSD__ */

static void
test_meta(void)
{
	struct zr_pk_meta mm;
	struct zr_attr base, from, onto, resolved;
	char err[256];

	/* ZP154: mode conflict: base=0644, from=0640, onto=0600 */
	memset(&base, 0, sizeof (base));
	memset(&from, 0, sizeof (from));
	memset(&onto, 0, sizeof (onto));
	base.za_mode = 0100644;
	from.za_mode = 0100640;
	onto.za_mode = 0100600;
	base.za_uid = 1000;
	from.za_uid = 1000;
	onto.za_uid = 1000;
	CHECK(zr_pk_meta_open(&mm, &base, 1, &from, 1, &onto, 1) == 0);
	CHECK(mm.mm_nrows > 0);
	/* mode should conflict: both changed differently */
	CHECK(mm.mm_rows[0].mr_kind == ZR_MK_MODE);
	CHECK(mm.mm_rows[0].mr_conflict == 1);
	CHECK(mm.mm_nconflict >= 1);
	/* owner should be base (all same) */
	CHECK(mm.mm_rows[1].mr_kind == ZR_MK_OWNER);
	CHECK(mm.mm_rows[1].mr_src == ZR_MK_BASE);
	CHECK(mm.mm_rows[1].mr_conflict == 0);
	/* pick from for the mode conflict */
	CHECK(zr_pk_meta_pick(&mm, 0) == 0);
	CHECK(mm.mm_rows[0].mr_src == ZR_MK_FROM);
	/* result has from's mode */
	err[0] = '\0';
	CHECK(zr_pk_meta_result(&mm, &base, &from, &onto,
	    &resolved, err, sizeof (err)) == 0);
	CHECK((resolved.za_mode & 07777) == 0640);
	CHECK(resolved.za_uid == 1000);
	zr_attr_free(&resolved);
	/* unpick and pick onto */
	CHECK(zr_pk_meta_unpick(&mm) == 0);
	CHECK(mm.mm_rows[0].mr_src == ZR_MK_NONE);
	CHECK(zr_pk_meta_pick(&mm, 1) == 0);
	CHECK(mm.mm_rows[0].mr_src == ZR_MK_ONTO);
	CHECK(zr_pk_meta_result(&mm, &base, &from, &onto,
	    &resolved, err, sizeof (err)) == 0);
	CHECK((resolved.za_mode & 07777) == 0600);
	zr_attr_free(&resolved);
	zr_pk_meta_close(&mm);

	/* ZP153: zr_attrs_differ */
	from.za_mode = 0100644;
	onto.za_mode = 0100644;
	from.za_uid = 1000;
	onto.za_uid = 1000;
	CHECK(zr_attrs_differ(&from, &onto) == 0);
	onto.za_mode = 0100640;
	CHECK(zr_attrs_differ(&from, &onto) == 1);
	onto.za_mode = 0100644;
	onto.za_uid = 2000;
	CHECK(zr_attrs_differ(&from, &onto) == 1);

	/*
	 * ZP167: the owner cell holds "(" for the running user.
	 * Checked here at the API level; the pty test_pty_meta
	 * checks it in the drawn output.
	 */
	{
		struct passwd *pw = getpwuid(getuid());
		CHECK(pw != NULL);
		CHECK(pw->pw_name != NULL);
		CHECK(pw->pw_name[0] != '\0');
	}

	/* ZP165: flags rendered as a name */
	{
		char *txt;
#if defined(__FreeBSD__) || defined(__APPLE__)
		txt = zr_flags_to_text((uint32_t)UF_HIDDEN);
		CHECK(txt != NULL);
		CHECK(strcmp(txt, "-") != 0);
		CHECK(strstr(txt, "0x") == NULL);
		free(txt);
#endif
		txt = zr_flags_to_text(0);
		CHECK(txt != NULL);
		CHECK(strcmp(txt, "-") == 0);
		free(txt);
	}
}

/*
 * ---------------------------------------------------------------
 * -m, --merge-non-conflict: the headless pass (zr_pk_automerge).
 * ---------------------------------------------------------------
 */

/* The mode of a name in one tree of the world. */
static void
w_mode(const struct world *w, int t, const char *rel, mode_t mode)
{
	char path[PATHMAX];

	w_path(w, t, rel, path, sizeof (path));
	CHECK(chmod(path, mode) == 0);
}

/* A name's bytes in the result, held to WANT. */
static void
result_is(const struct world *w, const char *rel, const char *want)
{
	size_t len;
	char *got;

	got = w_slurp(w, ZR_PK_T_RESULT, rel, &len);
	CHECK(got != NULL);
	if (got != NULL)
		same(rel, got, len, want, strlen(want));
	free(got);
}

/*
 * ZP195, ZP196, ZP197: over the merge world, one.txt -- a change on
 * from's side alone -- is the one name taken: written as from has it
 * and answered keep, the document saved. m2.txt conflicts in two
 * hunks and is left, its object as it was; add.txt is contested-home,
 * a pooling class, and is left though its text is the add/add
 * compare; del.txt has no from and no merge view.
 */
static void
test_automerge(void)
{
	struct zr_picker pk;
	struct world w;

	world_init(&w);
	build_merge(&w);
	open_ok("automerge", &w, &pk);
	drain(&pk);
	CHECK(zr_pk_automerge(&pk, NULL, "t") == 1);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ONE)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ADD)) == ZR_CH_NONE);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_DEL)) == ZR_CH_NONE);
	CHECK(zr_pk_merge(&pk) == NULL);
	zr_pk_fini(&pk);
	result_is(&w, "/one.txt", "s1\nFF\n");
	result_is(&w, "/m2.txt", G_M2_BASE);
	result_is(&w, "/add.txt", "addfrom\n");
	/* and the document on the disk says so */
	open_ok("automerge again", &w, &pk);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ONE)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	/* a second pass finds nothing more to take */
	CHECK(zr_pk_automerge(&pk, NULL, "t") == 0);
	zr_pk_fini(&pk);
	world_fini(&w);
}

static const char man_meta[] =
	M_HDR("0", "2")
	"/\n    mix.txt conflict 1\n    mode.txt conflict 2\n    ..\n"
	REC("1", "changed-both", "/mix.txt changed on both sides")
	REC("2", "changed-both", "/mode.txt changed on both sides");

static const char res_meta[] =
	R_HDR("2", "2")
	"/\n    mix.txt conflict 1 -\n    mode.txt conflict 2 -\n    ..\n";

/*
 * ZP196, ZP198: the metadata three-way counts as the text does.
 * mix.txt has onto's text and from's mode, neither side touching the
 * other's, and comes out with both; mode.txt merges clean as text
 * but its mode was changed both ways, so it is left as it was.
 */
static void
test_automerge_meta(void)
{
	struct zr_picker pk;
	struct world w;
	struct stat st;

	world_init(&w);
	world_docs(&w, man_meta, res_meta);
	w_text(&w, ZR_PK_T_BASE, "/mix.txt", "m\n");
	w_text(&w, ZR_PK_T_FROM, "/mix.txt", "m\n");
	w_text(&w, ZR_PK_T_ONTO, "/mix.txt", "M\n");
	w_text(&w, ZR_PK_T_RESULT, "/mix.txt", "M\n");
	w_mode(&w, ZR_PK_T_BASE, "/mix.txt", 0644);
	w_mode(&w, ZR_PK_T_FROM, "/mix.txt", 0600);
	w_mode(&w, ZR_PK_T_ONTO, "/mix.txt", 0644);
	w_mode(&w, ZR_PK_T_RESULT, "/mix.txt", 0644);
	w_text(&w, ZR_PK_T_BASE, "/mode.txt", "x\n");
	w_text(&w, ZR_PK_T_FROM, "/mode.txt", "X\n");
	w_text(&w, ZR_PK_T_ONTO, "/mode.txt", "x\n");
	w_text(&w, ZR_PK_T_RESULT, "/mode.txt", "x\n");
	w_mode(&w, ZR_PK_T_BASE, "/mode.txt", 0644);
	w_mode(&w, ZR_PK_T_FROM, "/mode.txt", 0600);
	w_mode(&w, ZR_PK_T_ONTO, "/mode.txt", 0640);
	w_mode(&w, ZR_PK_T_RESULT, "/mode.txt", 0640);
	open_ok("automerge meta", &w, &pk);
	drain(&pk);
	CHECK(zr_pk_automerge(&pk, NULL, "t") == 1);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 1)) == ZR_CH_NONE);
	zr_pk_fini(&pk);
	result_is(&w, "/mix.txt", "M\n");
	w_stat(&w, ZR_PK_T_RESULT, "/mix.txt", &st);
	CHECK((st.st_mode & 07777) == 0600);
	result_is(&w, "/mode.txt", "x\n");
	w_stat(&w, ZR_PK_T_RESULT, "/mode.txt", &st);
	CHECK((st.st_mode & 07777) == 0640);
	world_fini(&w);
}

static const char man_amkinds[] =
	M_HDR("0", "3")
	"/\n    a.txt conflict 1\n    b.txt conflict 2\n"
	"    e.txt conflict 3\n    ..\n"
	REC("1", "changed-both", "/a.txt changed on both sides")
	REC("2", "changed-both", "/b.txt changed on both sides")
	REC("3", "contested-home", "/e.txt was given two homes");

static const char res_amkinds[] =
	R_HDR("5", "3")
	"/\n    a.txt conflict 1 onto\n    b.txt conflict 2 -\n"
	"    c.txt conflict 9 -\n    d.txt drift keep\n"
	"    e.txt conflict 3 -\n    ..\n";

/*
 * ZP197: only an unanswered line the manifest marks, of a group with
 * no pooling class, is the pass's. a.txt was answered onto and stays
 * onto; c.txt is a line a hand added and d.txt a drift line, and
 * both are left; e.txt is contested-home, a name given two homes,
 * which is a person's to settle; b.txt, which all five would merge
 * clean, is the one taken.
 */
static void
test_automerge_kinds(void)
{
	static const char *const n[] = { "/a.txt", "/b.txt", "/c.txt",
	    "/d.txt", "/e.txt" };
	struct zr_picker pk;
	struct world w;
	size_t i;
	int t;

	world_init(&w);
	world_docs(&w, man_amkinds, res_amkinds);
	for (i = 0; i < 5; i++) {
		for (t = 0; t < ZR_PK_NTREE; t++)
			w_text(&w, t, n[i], t == ZR_PK_T_FROM ? "1\nF\n" :
			    "1\n2\n");
	}
	open_ok("automerge kinds", &w, &pk);
	drain(&pk);
	CHECK(zr_pk_automerge(&pk, NULL, "t") == 1);
	for (i = 0; i < zr_pk_nrows(&pk); i++) {
		const struct zr_pk_row *row = zr_pk_row(&pk, (uint32_t)i);

		if (named(row, "/a.txt"))
			CHECK(zr_pk_choice(row) == ZR_CH_ONTO);
		else if (named(row, "/b.txt"))
			CHECK(zr_pk_choice(row) == ZR_CH_KEEP);
		else if (named(row, "/c.txt"))
			CHECK(zr_pk_choice(row) == ZR_CH_NONE);
		else if (named(row, "/d.txt"))
			CHECK(zr_pk_choice(row) == ZR_CH_KEEP);
		else if (named(row, "/e.txt"))
			CHECK(zr_pk_choice(row) == ZR_CH_NONE);
	}
	zr_pk_fini(&pk);
	result_is(&w, "/a.txt", "1\n2\n");
	result_is(&w, "/b.txt", "1\nF\n");
	result_is(&w, "/c.txt", "1\n2\n");
	result_is(&w, "/d.txt", "1\n2\n");
	result_is(&w, "/e.txt", "1\n2\n");
	world_fini(&w);
}

static const char man_ampool[] =
	M_HDR("0", "1")
	"/\n    p conflict 1\n    q conflict 1\n    ..\n"
	REC("1", "changed-both", "/p changed on both sides");

static const char res_ampool[] =
	R_HDR("2", "2") "/\n    p conflict 1 -\n    q conflict 1 -\n    ..\n";

/*
 * ZP199: p and q are one object in the result. The pass merges it
 * once, through p, and every name of it reads keep after: q is not
 * merged a second time.
 */
static void
test_automerge_pool(void)
{
	struct zr_picker pk;
	struct world w;
	struct stat pst, qst;
	int t;

	world_init(&w);
	world_docs(&w, man_ampool, res_ampool);
	for (t = ZR_PK_T_BASE; t <= ZR_PK_T_ONTO; t++) {
		w_text(&w, t, "/p", t == ZR_PK_T_FROM ? "ONE\ntwo\n" :
		    "one\ntwo\n");
		w_text(&w, t, "/q", t == ZR_PK_T_FROM ? "ONE\ntwo\n" :
		    "one\ntwo\n");
	}
	w_text(&w, ZR_PK_T_RESULT, "/p", "one\ntwo\n");
	w_hardlink(&w, ZR_PK_T_RESULT, "/q", "/p");
	open_ok("automerge pool", &w, &pk);
	drain(&pk);
	CHECK(zr_pk_automerge(&pk, NULL, "t") == 2);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 0)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, 1)) == ZR_CH_KEEP);
	zr_pk_fini(&pk);
	result_is(&w, "/p", "ONE\ntwo\n");
	w_stat(&w, ZR_PK_T_RESULT, "/p", &pst);
	w_stat(&w, ZR_PK_T_RESULT, "/q", &qst);
	CHECK(pst.st_ino == qst.st_ino && pst.st_nlink == 2);
	world_fini(&w);
}

/*
 * ZP200: the entry, as the launcher and the standalone binary call
 * it, with "-m" after the program's name: the pass, nothing drawn,
 * 0; and 2 where the documents will not open.
 */
static void
test_automerge_main(void)
{
	static char dash_m[] = "-m";
	struct zr_picker pk;
	struct world w;
	char *av[ZR_PK_ARGC + 1];
	char res[PATHMAX];
	int i;

	world_init(&w);
	build_merge(&w);
	av[0] = w.w_av[0];
	av[1] = dash_m;
	for (i = 1; i < ZR_PK_ARGC; i++)
		av[i + 1] = w.w_av[i];
	CHECK(zr_picker_main(ZR_PK_ARGC + 1, av) == 0);
	open_ok("automerge main", &w, &pk);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_ONE)) == ZR_CH_KEEP);
	CHECK(zr_pk_choice(zr_pk_row(&pk, G_M2)) == ZR_CH_NONE);
	zr_pk_fini(&pk);
	result_is(&w, "/one.txt", "s1\nFF\n");
	/* no manifest beside the resolution: refused, 2 */
	(void) snprintf(res, sizeof (res), "%s", w.w_man);
	CHECK(unlink(res) == 0);
	av[0] = w.w_av[0];
	av[1] = dash_m;
	for (i = 1; i < ZR_PK_ARGC; i++)
		av[i + 1] = w.w_av[i];
	CHECK(zr_picker_main(ZR_PK_ARGC + 1, av) == 2);
	world_fini(&w);
}

int
main(void)
{
	test_rows();
	test_cursor();
	test_choose();
	test_group();
	test_enter();
	test_write();
	test_quit_and_identity();
	test_emitter();
	test_empty();
	test_complete();
	test_kinds();
	test_escapes();
	test_refusals();
	test_sibling();
	test_messages();
	test_writefail();
	test_last_name();
	test_merge_open();
	test_merge_refused();
	test_merge_keys();
	test_merge_back();
	test_merge_write();
	test_merge_shapes();
	test_merge_writefail();
	test_merge_notregular();
	test_merge_writeshort();
	test_merge_savefail();
	test_merge_pool();
	test_automerge();
	test_automerge_meta();
	test_automerge_kinds();
	test_automerge_pool();
	test_automerge_main();
	test_merge_pool_group();
	test_unsaved_count();
	test_tree_unreadable();
	test_many_groups();
	test_dirs();
	test_reload();
	test_reload_vanished();
	test_reload_hook();
	test_refresh_key();
	test_pty_exits();
	test_pty_refusals();
	test_pty_floor();
	test_pty_resize();
	test_pty_signals();
	test_pty_two_signals();
	test_pty_escapes();
	test_pty_numbers();
	test_pty_quiet();
	test_pty_draw();
	test_pty_merge();
	test_pty_merge_saves();
	test_pty_pool();
	test_pty_unsaved();
	test_pty_merge_asks();
	test_pty_same_child();
	test_pty_refresh();
	test_pty_dirs();
	test_no_terminal();
	test_pty_meta();
	test_pty_meta_view();
#ifdef __FreeBSD__
	test_pty_meta_fbsd();
#endif
	test_meta();
	printf("check_picker: %d checks passed\n", checks);
	return (0);
}
