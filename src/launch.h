/* The child that edits the resolution at the conflicts gate. */

#ifndef	ZR_LAUNCH_H
#define	ZR_LAUNCH_H

#include <signal.h>
#include <stddef.h>

/*
 * What --interactive asks for, as one call. The tool's whole
 * contract with a picker is a child process, the resolution file it
 * edits and its exit status: nothing passes in memory, and the
 * document is read back off the disk afterwards through the parser
 * --continue reads it with (sprints/sprint-6/implementation-plan.md,
 * ground rule 2).
 *
 * command is -i's value, the command line that edits the file, and
 * NULL asks for the built-in picker. A value keeps its own flags --
 * "code --wait" is one command and is never split -- because the
 * child is
 *
 *	/bin/sh -c 'CMD "$@"' CMD RESOLUTION
 *
 * which is how git runs an editor: the command's flags survive, and
 * the path arrives as a positional parameter that the shell never
 * interpolates into anything.
 *
 * resolution is the path that child is given. The other four are the
 * directories the tool has the trees at -- the two sides and the
 * base under their .zfs/snapshot paths, the result at its private
 * mount -- which only the built-in picker is handed, in the argv
 * zr_launch_argv builds; "" stands for a tree there is no path for,
 * which is what a verb has for base and what a side that is gone
 * has. An editor somebody named gets the resolution's path alone and
 * finds the manifest beside it by the sibling rule.
 */
struct zr_launch {
	const char	*command;	/* -i's value; NULL is the built-in */
	const char	*resolution;	/* the resolution's path */
	const char	*base;		/* the four trees' directories, for */
	const char	*from;		/* the built-in; "" where a tree has */
	const char	*onto;		/* no path */
	const char	*result;
	/*
	 * The refresh hook, called by the built-in picker's r key in
	 * the forked child.  It re-walks the trees and rewrites the
	 * resolution as the gate does, so the picker can re-read it
	 * and show any drift a hand made while it was suspended.
	 * Returns 0, or -1 with one line in err.  NULL in the
	 * standalone binary and in an -i CMD editor, whose r key
	 * re-reads the documents only.
	 *
	 * It runs in the child's copy of the tool's memory, so
	 * nothing it opens leaks to the parent: the parent reads the
	 * file back when the child exits, as it does today.
	 */
	int		(*refresh)(void *rarg, char *err, size_t errlen);
	void		*rarg;
	/*
	 * -m, --merge-non-conflict: the built-in, headless. It merges
	 * three ways every conflict whose merge has no conflict, writes
	 * each into the result and answers it keep, saves the document
	 * and exits, drawing nothing; what it leaves is read back as
	 * -i's is. command is NULL and refresh unused for it.
	 */
	int		merge;
	/*
	 * The tool's stop flag, raised by its own handler for a
	 * SIGINT, SIGTERM or SIGHUP, or NULL for none. A stop caught
	 * before the launch has already been delivered, so nothing
	 * the launcher does with the signals would reach the child
	 * with it: the flag is read once the three are blocked, and a
	 * raised one leaves the child unopened and the launch failed
	 * (ZI47).
	 */
	volatile sig_atomic_t	*stop;
};

/*
 * How many arguments the built-in child is given, argv[0] counted:
 * ZR_LAUNCH_ARGC for -i's picker, and one more, the "-m" after the
 * program's name, for the merge (ZR_LAUNCH_ARGMAX).
 */
#define	ZR_LAUNCH_ARGC		6
#define	ZR_LAUNCH_ARGMAX	(ZR_LAUNCH_ARGC + 1)

/*
 * Fork the child, wait for it, and say what became of it. Returns 0
 * when it exited 0 -- the one status that means the tool may go on
 * -- and otherwise non-zero with one line in err: the status it
 * exited with, the signal it died of, the command that could not be
 * run at all, the fork that failed, or the stop that came in before
 * the fork and left the child unopened. Every one of those leaves the
 * gate standing, and nothing here reopens the child by itself
 * (ruling 3 of the plan).
 *
 * stdout and stderr are flushed before the fork, so that no buffer
 * of the parent's is written twice. While it waits the parent
 * ignores SIGINT and SIGQUIT the way system(3) does, so that a
 * Ctrl-C reaches the editor and not the tool, and forwards a SIGTERM
 * to the child; the three dispositions it found are put back after
 * the wait. Where its own standard input is a terminal it saves the
 * termios before the fork and puts them back after the wait if the
 * child left them changed -- the launcher's half of ground rule 6,
 * which stands whether the child is our picker or an editor that
 * crashed.
 *
 * One launch is in flight at a time: the tool is one process at one
 * gate, and the pid the SIGTERM handler forwards to is a variable of
 * this file's.
 */
int zr_launch(const struct zr_launch *lp, char *err, size_t errlen);

/*
 * Every descriptor above the three standard ones, closed. It is the
 * forked built-in child's first act, in place of the exec that would
 * have fired each descriptor's close-on-exec: the child is called and
 * not exec'd, so without this it holds every descriptor the tool had
 * open -- /dev/zfs among them -- and an orphaned picker after a
 * SIGKILL holds each of them (L6 of the code review of 2026-09-11).
 * The walk roots at the private mount used to be in that set and are
 * not any more: both gates let their walks go before the fork (L1).
 * closefrom(3) where the system has it, and a loop to the open-file
 * limit where it does not.
 *
 * It is exported so a test can make the call the way the argv
 * builder above is exported so a test can read the argv: what the
 * child does is not otherwise visible from outside it. Nothing but
 * a child that is about to hand the process over should ever call
 * it; standard input, output and error are left alone.
 */
void zr_launch_closefds(void);

/*
 * The built-in child's argv, built into the caller's array:
 *
 *	zfs_rebase-picker RESOLUTION BASE FROM ONTO RESULT
 *	zfs_rebase-picker -m RESOLUTION BASE FROM ONTO RESULT
 *
 * the second for lp->merge, and a NULL after them, so n must be one
 * more than the count. Returns the argument count, or -1 where the
 * array is too small.
 * The entries point into lp's own strings, which the caller owns;
 * a NULL there is given to the child as "".
 */
int zr_launch_argv(const struct zr_launch *lp, char *argv[], int n);

#endif	/* ZR_LAUNCH_H */
