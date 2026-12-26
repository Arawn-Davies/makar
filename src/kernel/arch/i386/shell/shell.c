/*
 * shell.c -- kernel REPL core: line input, tokenisation, and command dispatch.
 *
 * Provides:
 *   shell_readline() - echoes input, handles backspace, ends on Enter
 *   shell_run()      - infinite prompt loop (Medli-style UX)
 *
 * Command implementations live in shell_cmds.c and shell_help.c.
 */

#include "shell_priv.h"

#include <kernel/shell.h>
#include <kernel/auth.h>
#include <kernel/keyboard.h>
#include <kernel/vtty.h>
#include <kernel/tty.h>
#include <kernel/version.h>
#include <kernel/vga.h>
#include <kernel/vesa.h>
#include <kernel/vesa_tty.h>
#include <kernel/serial.h>
#include <kernel/vfs.h>
#include <kernel/sh_script.h>
#include <kernel/timer.h>
#include <kernel/task.h>
#include <kernel/signal.h>
#include <kernel/ktest.h>

#include <string.h>

/* ---------------------------------------------------------------------------
 * Command history ring-buffer (SHELL_HISTORY_SIZE most-recent entries).
 * --------------------------------------------------------------------------- */
#define SHELL_HISTORY_SIZE 16

static char s_history[SHELL_HISTORY_SIZE][SHELL_MAX_INPUT];
static int  s_hist_count = 0;  /* valid entries (capped at SHELL_HISTORY_SIZE) */
static int  s_hist_head  = 0;  /* index of the next write slot                 */

int shell_cancel_requested(void)
{
    if (!sig_check_and_clear(SIGINT))
        return 0;

    /* Ctrl-C is also routed as a byte for readline/raw-mode consumers.
     * Built-ins do not read stdin while they run, so drain the matching
     * byte now; otherwise the next prompt would immediately see ^C. */
    while (keyboard_poll()) {}
    t_writestring("^C\n");
    return 1;
}

static void history_push(const char *line)
{
    if (!line || !*line)
        return;
    strncpy(s_history[s_hist_head], line, SHELL_MAX_INPUT - 1);
    s_history[s_hist_head][SHELL_MAX_INPUT - 1] = '\0';
    s_hist_head = (s_hist_head + 1) % SHELL_HISTORY_SIZE;
    if (s_hist_count < SHELL_HISTORY_SIZE)
        s_hist_count++;
}

/* ago=0 → most-recent entry; returns NULL when out of range. */
static const char *history_get(int ago)
{
    if (ago < 0 || ago >= s_hist_count)
        return NULL;
    int idx = (s_hist_head - 1 - ago + SHELL_HISTORY_SIZE) % SHELL_HISTORY_SIZE;
    return s_history[idx];
}

/* Forward declaration - defined later in this file. */
static void shell_print_prompt(void);

/* Default executable search path, used when the PATH shell variable is
 * unset.  Colon-separated, Unix-style.  The PATH variable (set like any
 * other shell var, e.g. `PATH=/usr/bin:/apps`) overrides it and is
 * consulted by both command dispatch and tab completion. */
#define SHELL_DEFAULT_PATH "/apps"

/* Resolve the effective PATH string: the per-task PATH variable if set,
 * else the built-in default. */
static const char *shell_path_string(void)
{
    const char *p = sh_vars_get("PATH");
    return (p && *p) ? p : SHELL_DEFAULT_PATH;
}

/* Write the idx-th PATH directory into `out`, guaranteeing a trailing
 * '/'.  Returns 1 if that index exists (non-empty segment), 0 otherwise.
 * Lets callers loop `for (i = 0; shell_path_dir(i, buf, n); i++)`. */
static int shell_path_dir(int idx, char *out, size_t outsz)
{
    const char *p = shell_path_string();
    for (int i = 0; i < idx; i++) {
        const char *c = strchr(p, ':');
        if (!c) return 0;
        p = c + 1;
    }
    if (!*p) return 0;
    const char *end = strchr(p, ':');
    size_t len = end ? (size_t)(end - p) : strlen(p);
    if (len == 0 || len + 2 > outsz) return 0;
    memcpy(out, p, len);
    if (out[len - 1] != '/') out[len++] = '/';   /* normalise trailing slash */
    out[len] = '\0';
    return 1;
}

/* makbox applets - tab completion advertises these as first-token
 * candidates even though no standalone <name>.elf exists on PATH. */
static const char *const s_makbox_applets[] = {
    "ls", "cat", "cmp", "cp", "mv", "rm", "mkdir", "rmdir", "echo", "pwd", NULL,
};

/* ---------------------------------------------------------------------------
 * readline_redraw – repaint the input line in-place and position cursors.
 *
 * VGA uses vga_start_col/row (always 80 cols).
 * VESA uses vesa_start_col/row (tty_cols wide, which differs from VGA_WIDTH).
 * Passing separate VESA coords avoids the t_row=0 desync that occurs when
 * VESA is active and the VGA row counter wraps.
 * --------------------------------------------------------------------------- */
static void readline_redraw(const char *buf, size_t len, size_t cur,
                             size_t erase_to,
                             size_t vga_start_col, size_t vga_start_row,
                             uint32_t vesa_start_col, uint32_t vesa_start_row)
{
    uint32_t vcols = vesa_tty_is_ready() ? vesa_tty_get_cols() : VGA_WIDTH;
    size_t render_to = (erase_to > len) ? erase_to : len;

    for (size_t i = 0; i <= render_to; i++) {
        char ch = (i < len) ? buf[i] : ' '; /* spaces erase any previous content */

        size_t vga_lp  = vga_start_col + i;
        size_t vga_row = vga_start_row + vga_lp / VGA_WIDTH;
        size_t vga_col = vga_lp % VGA_WIDTH;
        VGA_MEMORY[vga_row * VGA_WIDTH + vga_col] = make_vgaentry(ch, SHELL_COLOR_VGA);

        if (vesa_tty_is_ready()) {
            uint32_t vlp = vesa_start_col + (uint32_t)i;
            vesa_tty_put_at(ch, vlp % vcols, vesa_start_row + vlp / vcols);
        }
    }

    /* VGA hardware cursor */
    size_t cp = vga_start_col + cur;
    update_cursor(vga_start_row + cp / VGA_WIDTH, cp % VGA_WIDTH);

    /* VESA internal cursor */
    if (vesa_tty_is_ready()) {
        uint32_t vcp = vesa_start_col + (uint32_t)cur;
        vesa_tty_set_cursor(vcp % vcols, vesa_start_row + vcp / vcols);
    }
}

/* ---------------------------------------------------------------------------
 * Tab-completion VFS callback and context
 * --------------------------------------------------------------------------- */

typedef struct {
    const char *pfx;
    size_t      pfxlen;
    int         n;
    char        matches[32][64];
    int         is_dir[32];
} tab_vctx_t;

static void tab_complete_cb(const char *name, int is_dir, void *ctx)
{
    tab_vctx_t *v = (tab_vctx_t *)ctx;
    if (v->n >= 32) return;
    if (strncmp(name, v->pfx, v->pfxlen) != 0) return;
    strncpy(v->matches[v->n], name, 63);
    v->matches[v->n][63] = '\0';
    v->is_dir[v->n] = is_dir;
    v->n++;
}

/* First-token completion variant: only accept regular files ending in
 * ".elf"; record the name with the extension stripped so the suggestion
 * matches what the user actually types to run it. */
static void tab_app_cb(const char *name, int is_dir, void *ctx)
{
    if (is_dir) return;
    tab_vctx_t *v = (tab_vctx_t *)ctx;
    if (v->n >= 32) return;
    size_t nlen = strlen(name);
    if (nlen < 4 || strcmp(name + nlen - 4, ".elf") != 0) return;
    size_t base_len = nlen - 4;
    if (base_len < v->pfxlen) return;
    if (strncmp(name, v->pfx, v->pfxlen) != 0) return;
    /* Avoid duplicates if the same name exists on multiple app paths. */
    for (int i = 0; i < v->n; i++) {
        if (strncmp(v->matches[i], name, base_len) == 0 &&
            v->matches[i][base_len] == '\0')
            return;
    }
    if (base_len > 63) base_len = 63;
    memcpy(v->matches[v->n], name, base_len);
    v->matches[v->n][base_len] = '\0';
    v->is_dir[v->n] = 0;
    v->n++;
}

/* ---------------------------------------------------------------------------
 * shell_readline – read a line from the PS/2 keyboard into buf.
 *
 * Handles:
 *   Printable       – insert at cursor (inline editing).
 *   '\b'            – delete char before cursor.
 *   KEY_ARROW_LEFT  – move cursor left within the line.
 *   KEY_ARROW_RIGHT – move cursor right within the line.
 *   KEY_ARROW_UP    – recall older history entry.
 *   KEY_ARROW_DOWN  – recall newer entry (or restore working line).
 *   '\n' / '\r'     – end of line.
 * Always NUL-terminates buf.  Reads at most (max - 1) characters.
 * --------------------------------------------------------------------------- */
void shell_readline(char *buf, size_t max)
{
    size_t len      = 0;
    size_t cur      = 0;             /* cursor position within buf            */
    size_t drawn    = 0;             /* chars rendered on screen (for erasure)*/
    int    hist_pos = -1;            /* -1 = not in history-navigation mode   */
    char   work[SHELL_MAX_INPUT];    /* in-progress line saved on first ↑     */

    /* zsh-style tab cycling state.  When `tc_active`, repeated Tab presses
     * cycle through `tc_matches[0..tc_n)` replacing the basename at
     * `tc_name_start..tc_name_start+tc_cur_len` in `buf`.  Any non-Tab key
     * commits the current cycle (clears tc_active). */
    int    tc_active = 0;
    int    tc_n      = 0;
    int    tc_idx    = 0;
    size_t tc_name_start = 0;
    size_t tc_cur_len    = 0;
    char   tc_matches[32][64];
    int    tc_is_dir[32];

    buf[0]  = '\0';
    work[0] = '\0';

    /* Sync sentinel for the in-guest test drivers: emit a
     * structured marker the moment the shell is ready to accept the
     * next line of input.  Lets tests replace fixed `sleep N` with
     * "wait until you see [shell:ready vt=X]", eliminating the
     * timing-race flakes that plagued the typo-doesnt-clear scenario
     * under TCG.  Cheap: one line per prompt; gated by g_serial_verbose
     * so production boots without `verbose on` don't pay for it. */
    if (g_serial_verbose) {
        task_t *t = task_current();
        int vt = t ? t->tty : -1;
        Serial_WriteString("[shell:ready vt=");
        Serial_WriteDec((uint32_t)(vt < 0 ? 0u : (uint32_t)vt));
        Serial_WriteString("]\n");
    }

    /* Capture where the prompt ended.  VGA uses t_column/t_row (wraps at
     * VGA_WIDTH and resets t_row=0 when VESA is active).  VESA tracks its
     * own cursor which must be read separately to avoid the t_row=0 desync. */
    size_t   rl_col      = t_column;
    size_t   rl_row      = t_row;
    uint32_t vesa_rl_col = vesa_tty_is_ready() ? vesa_tty_get_col() : (uint32_t)t_column;
    uint32_t vesa_rl_row = vesa_tty_is_ready() ? vesa_tty_get_row() : (uint32_t)t_row;

    while (1) {
        unsigned char c = keyboard_getchar();

        /* Any non-Tab key commits an in-progress tab cycle: the currently
         * pasted match stays in buf, and `c` proceeds to its normal
         * handler below.  FOCUS_GAIN is a sentinel ignored downstream;
         * don't let it nuke the cycle. */
        if (c != '\t' && c != KEY_FOCUS_GAIN)
            tc_active = 0;

        if (c == '\n' || c == '\r') {
            /* Sync VGA tty state to end of line, then emit newline. */
            size_t end = rl_col + len;
            t_row      = rl_row + end / VGA_WIDTH;
            t_column   = end % VGA_WIDTH;
            if (vesa_tty_is_ready()) {
                uint32_t vcols = vesa_tty_get_cols();
                uint32_t vend  = vesa_rl_col + (uint32_t)len;
                vesa_tty_set_cursor(vend % vcols, vesa_rl_row + vend / vcols);
            }
            t_putchar('\n');  /* also writes '\n' to serial via tty.c */
            break;
        }

        if (c == '\b') {
            if (cur > 0) {
                for (size_t i = cur - 1; i < len - 1; i++)
                    buf[i] = buf[i + 1];
                len--;
                cur--;
                buf[len] = '\0';
                Serial_WriteChar('\b');
                size_t et = (drawn > len) ? drawn : len;
                drawn = len;
                readline_redraw(buf, len, cur, et,
                                rl_col, rl_row, vesa_rl_col, vesa_rl_row);
            }
            hist_pos = -1;
            continue;
        }

        /* ---- Inline cursor movement ---- */
        if (c == KEY_ARROW_LEFT) {
            if (cur > 0) {
                cur--;
                size_t cp = rl_col + cur;
                update_cursor(rl_row + cp / VGA_WIDTH, cp % VGA_WIDTH);
                if (vesa_tty_is_ready()) {
                    uint32_t vcols = vesa_tty_get_cols();
                    uint32_t vcp   = vesa_rl_col + (uint32_t)cur;
                    vesa_tty_set_cursor(vcp % vcols, vesa_rl_row + vcp / vcols);
                }
            }
            continue;
        }

        if (c == KEY_ARROW_RIGHT) {
            if (cur < len) {
                cur++;
                size_t cp = rl_col + cur;
                update_cursor(rl_row + cp / VGA_WIDTH, cp % VGA_WIDTH);
                if (vesa_tty_is_ready()) {
                    uint32_t vcols = vesa_tty_get_cols();
                    uint32_t vcp   = vesa_rl_col + (uint32_t)cur;
                    vesa_tty_set_cursor(vcp % vcols, vesa_rl_row + vcp / vcols);
                }
            }
            continue;
        }

        /* ---- History navigation ---- */
        if (c == KEY_ARROW_UP || c == KEY_ARROW_DOWN) {
            int new_pos;

            if (c == KEY_ARROW_UP) {
                if (hist_pos < 0) {
                    strncpy(work, buf, max - 1);
                    work[max - 1] = '\0';
                }
                new_pos = (hist_pos < 0) ? 0 : hist_pos + 1;
                if (new_pos >= s_hist_count)
                    new_pos = s_hist_count - 1;
            } else {
                new_pos = hist_pos - 1;
            }

            const char *entry;
            if (new_pos < 0) {
                entry    = work;
                hist_pos = -1;
            } else {
                entry = history_get(new_pos);
                if (!entry) continue;
                hist_pos = new_pos;
            }

            strncpy(buf, entry, max - 1);
            buf[max - 1] = '\0';
            len = strlen(buf);
            cur = len;
            size_t et2 = (drawn > len) ? drawn : len;
            drawn = len;
            readline_redraw(buf, len, cur, et2,
                            rl_col, rl_row, vesa_rl_col, vesa_rl_row);
            continue;
        }

        /* Ctrl+C: abort current line.  The kernel keyboard ISR already
         * delivers SIGINT to the focused task (us) -- the shell task
         * installed SIG_IGN for SIGINT at startup so sig_deliver just
         * clears the bit instead of terminating us.  The 0x03 byte
         * routed via kb_route is what we read here; this branch is the
         * shell's cooperative response (echo "^C" and drop the line). */
        if (c == KEY_CTRL_C) {
            t_writestring("^C\n");
            buf[0] = '\0';
            return;
        }

        /* TTY focus gained: vtty_switch has already repainted the framebuffer
         * from this TTY's backing grid (vt_buf), which already contains the
         * full prompt + accumulated input.  Just drop the sentinel byte and
         * keep reading - no clear, no reprint, no redraw.  Linux VT behaviour. */
        if (c == KEY_FOCUS_GAIN) {
            continue;
        }

        /* Tab completion. */
        if (c == '\t') {
            /* Already cycling?  Advance to the next match and replace the
             * basename region in-place; no re-collection of matches. */
            if (tc_active && tc_n > 1 && cur == len) {
                tc_idx = (tc_idx + 1) % tc_n;
                /* Erase current cycled name. */
                size_t erase_n = tc_cur_len;
                if (erase_n > cur - tc_name_start) erase_n = cur - tc_name_start;
                len -= erase_n;
                cur -= erase_n;
                /* Paste new match. */
                const char *m = tc_matches[tc_idx];
                size_t mlen = strlen(m);
                if (mlen > 63) mlen = 63;
                size_t inserted = 0;
                for (size_t i = 0; i < mlen && len < max - 1; i++) {
                    buf[cur++] = m[i]; len++; inserted++;
                }
                if (tc_is_dir[tc_idx] && len < max - 1) {
                    buf[cur++] = '/'; len++; inserted++;
                }
                buf[len] = '\0';
                tc_cur_len = inserted;
                size_t etc = (drawn > len) ? drawn : len;
                drawn = len;
                readline_redraw(buf, len, cur, etc,
                                rl_col, rl_row, vesa_rl_col, vesa_rl_row);
                continue;
            }
            tc_active = 0;
            /* Find word start (scan left for space or start of buf). */
            size_t ws = cur;
            while (ws > 0 && buf[ws - 1] != ' ') ws--;
            const char *word = buf + ws;
            size_t wlen = cur - ws;

            /* Is this the first (command) token? */
            int is_cmd = 1;
            for (size_t i = 0; i < ws; i++) {
                if (buf[i] != ' ') { is_cmd = 0; break; }
            }
            /* Path-style word ('/abs/...' or './rel/...' or contains a '/')
             * always completes against the VFS, regardless of token
             * position - bash treats `./fo<TAB>` and `ls /etc/fo<TAB>` the
             * same way: enumerate the named directory. */
            int is_path = 0;
            for (size_t i = 0; i < wlen; i++)
                if (word[i] == '/') { is_path = 1; break; }

            /* Collect matches using tab_vctx_t / tab_complete_cb defined above. */
            tab_vctx_t vctx;
            vctx.pfx    = word;
            vctx.pfxlen = wlen;
            vctx.n      = 0;
            int nmatches = 0;
            /* Length of the prefix the match should *extend*: equals wlen for
             * first-token (command) completion, but only the basename portion
             * of word for path-style completion - matches contain basenames
             * only, so we must skip the dir part of word when figuring out
             * how many chars of the match are already typed. */
            size_t match_prefix_len = wlen;

            if (is_cmd && !is_path) {
                /* Bash-style first-token completion: built-ins + every ELF
                 * on the search path + entries in CWD whose name parses as
                 * an executable.  Order matters only for ranking duplicates;
                 * tab_app_cb dedupes by base name. */
                static const shell_cmd_entry_t *mods[] = {
                    help_cmds, display_cmds, system_cmds,
                    disk_cmds, fs_cmds, apps_cmds, NULL
                };
                for (int mi = 0; mods[mi] && vctx.n < 32; mi++) {
                    for (const shell_cmd_entry_t *e = mods[mi];
                         e->name && vctx.n < 32; e++) {
                        tab_complete_cb(e->name, 0, &vctx);
                    }
                }
                /* makbox applets - dispatched at exec time via the
                 * fallback, but expose them to TAB so the UX matches
                 * what users expect of `ls`/`cat`/etc. */
                for (int ai = 0; s_makbox_applets[ai] && vctx.n < 32; ai++)
                    tab_complete_cb(s_makbox_applets[ai], 0, &vctx);
                /* PATH dirs (from the PATH variable or the default).
                 * shell_path_dir yields a trailing '/'; trim it before
                 * vfs_complete for consistent normalisation. */
                char dir[VFS_PATH_MAX];
                for (int p = 0; vctx.n < 32 &&
                                shell_path_dir(p, dir, sizeof(dir)); p++) {
                    size_t dlen = strlen(dir);
                    if (dlen > 1 && dir[dlen - 1] == '/') dir[--dlen] = '\0';
                    vfs_complete(dir, word, tab_app_cb, &vctx);
                }
                /* CWD: pick up `./foo` style executables typed without the
                 * leading "./".  Same .elf-stripping rule as PATH dirs. */
                if (vctx.n < 32)
                    vfs_complete(vfs_getcwd(), word, tab_app_cb, &vctx);
                nmatches = vctx.n;
            } else {
                /* Complete from VFS: split word into dir_part + file_prefix. */
                char dir_part[128];
                const char *file_prefix;
                const char *last_slash = NULL;
                for (size_t i = 0; i < wlen; i++)
                    if (word[i] == '/') last_slash = word + i;

                if (last_slash) {
                    size_t dlen = (size_t)(last_slash - word);
                    if (dlen == 0) {
                        dir_part[0] = '/'; dir_part[1] = '\0';
                    } else {
                        if (dlen > 127) dlen = 127;
                        memcpy(dir_part, word, dlen);
                        dir_part[dlen] = '\0';
                    }
                    file_prefix = last_slash + 1;
                } else {
                    strncpy(dir_part, vfs_getcwd(), 127);
                    dir_part[127] = '\0';
                    file_prefix = word;
                }

                vctx.pfx    = file_prefix;
                vctx.pfxlen = strlen(file_prefix);
                vfs_complete(dir_part, file_prefix, tab_complete_cb, &vctx);
                nmatches = vctx.n;
                /* User has typed only the basename portion of the match;
                 * insertion below extends from there. */
                match_prefix_len = vctx.pfxlen;
            }

            if (nmatches == 1) {
                /* Insert remainder of the single match. */
                size_t mlen = strlen(vctx.matches[0]);
                int    inserted_any = 0;
                for (size_t i = match_prefix_len; i < mlen && len < max - 1; i++) {
                    for (size_t j = len; j > cur; j--)
                        buf[j] = buf[j - 1];
                    buf[cur++] = vctx.matches[0][i];
                    len++;
                    inserted_any = 1;
                }
                /* Trailing affix: '/' for directories so the next TAB drills
                 * into the dir; ' ' for finished tokens (commands or files)
                 * so the user can immediately type the next argument.  Match
                 * bash's behaviour: only append when the cursor is at the
                 * end and nothing's already there.  Skip the space when we
                 * inserted nothing AND the next char is already a space - no
                 * point typing one twice. */
                if (vctx.is_dir[0] && len < max - 1) {
                    for (size_t j = len; j > cur; j--)
                        buf[j] = buf[j - 1];
                    buf[cur++] = '/';
                    len++;
                } else if (!vctx.is_dir[0] && len < max - 1 &&
                           (cur == len || buf[cur] != ' ')) {
                    /* Append space - even if no chars were inserted, so users
                     * of unique-prefix names (cat, cd) get visible feedback
                     * that the match succeeded. */
                    (void)inserted_any;
                    for (size_t j = len; j > cur; j--)
                        buf[j] = buf[j - 1];
                    buf[cur++] = ' ';
                    len++;
                }
                buf[len] = '\0';
                size_t et3 = (drawn > len) ? drawn : len;
                drawn = len;
                readline_redraw(buf, len, cur, et3,
                                rl_col, rl_row, vesa_rl_col, vesa_rl_row);
            } else if (nmatches > 1) {
                /* Compute longest common prefix across matches.  If the LCP
                 * extends beyond what the user has typed, insert the
                 * extension and stay in non-cycling mode (zsh's first-Tab
                 * "smart" extension).  Otherwise enter cycling mode so the
                 * next Tab presses cycle through the matches in place. */
                size_t lcp = strlen(vctx.matches[0]);
                for (int i = 1; i < nmatches; i++) {
                    size_t k = 0;
                    while (k < lcp && vctx.matches[i][k] == vctx.matches[0][k])
                        k++;
                    lcp = k;
                }

                /* Only the basename portion is what the user has typed
                 * (path-style completions strip the dir part), so compare
                 * lcp to match_prefix_len. */
                if (lcp > match_prefix_len && cur == len) {
                    /* Extend by LCP - already-typed.  No cycling yet. */
                    for (size_t i = match_prefix_len; i < lcp && len < max - 1; i++) {
                        buf[cur++] = vctx.matches[0][i]; len++;
                    }
                    buf[len] = '\0';
                    size_t etL = (drawn > len) ? drawn : len;
                    drawn = len;
                    readline_redraw(buf, len, cur, etL,
                                    rl_col, rl_row, vesa_rl_col, vesa_rl_row);
                    continue;
                }

                /* Cycling only makes sense when the cursor is at the end
                 * of the line; otherwise the in-place erase/insert below
                 * would mangle the trailing characters.  Fall back to the
                 * old listing behaviour for that edge case. */
                if (cur != len) {
                    t_putchar('\n');
                    for (int i = 0; i < nmatches; i++) {
                        t_writestring(vctx.matches[i]);
                        if (vctx.is_dir[i]) t_putchar('/');
                        t_putchar(' ');
                    }
                    t_putchar('\n');
                    t_writestring(SHELL_USERNAME "@" SHELL_HOSTNAME " ");
                    t_writestring(vfs_getcwd());
                    t_writestring("~> ");
                    rl_col = t_column;
                    rl_row = t_row;
                    if (vesa_tty_is_ready()) {
                        vesa_rl_col = vesa_tty_get_col();
                        vesa_rl_row = vesa_tty_get_row();
                    }
                    size_t et4 = (drawn > len) ? drawn : len;
                    drawn = len;
                    readline_redraw(buf, len, cur, et4,
                                    rl_col, rl_row, vesa_rl_col, vesa_rl_row);
                    continue;
                }

                /* Enter cycle mode: snapshot matches, erase the typed
                 * basename, and paste matches[0].  Subsequent Tabs hit
                 * the tc_active branch at the top. */
                tc_n   = nmatches;
                tc_idx = 0;
                memcpy(tc_matches, vctx.matches, sizeof(tc_matches));
                memcpy(tc_is_dir, vctx.is_dir, sizeof(tc_is_dir));
                /* name_start = where the basename begins in buf. */
                tc_name_start = cur - match_prefix_len;
                /* Erase the typed prefix from buf. */
                len -= match_prefix_len;
                cur -= match_prefix_len;
                /* Paste matches[0]. */
                const char *m = tc_matches[0];
                size_t mlen = strlen(m);
                if (mlen > 63) mlen = 63;
                size_t inserted = 0;
                for (size_t i = 0; i < mlen && len < max - 1; i++) {
                    buf[cur++] = m[i]; len++; inserted++;
                }
                if (tc_is_dir[0] && len < max - 1) {
                    buf[cur++] = '/'; len++; inserted++;
                }
                buf[len] = '\0';
                tc_cur_len = inserted;
                tc_active = 1;
                size_t etc0 = (drawn > len) ? drawn : len;
                drawn = len;
                readline_redraw(buf, len, cur, etc0,
                                rl_col, rl_row, vesa_rl_col, vesa_rl_row);
            }
            continue;
        }

        /* Accept printable ASCII; silently drop everything else. */
        if (c < 0x20 || c > 0x7E)
            continue;

        hist_pos = -1;

        if (len < max - 1) {
            for (size_t i = len; i > cur; i--)
                buf[i] = buf[i - 1];
            buf[cur] = c;
            len++;
            cur++;
            buf[len] = '\0';
            Serial_WriteChar(c);
            drawn = len;
            readline_redraw(buf, len, cur, len,
                            rl_col, rl_row, vesa_rl_col, vesa_rl_row);
        }
    }

    buf[len] = '\0';
}

/* ---------------------------------------------------------------------------
 * shell_parse – split line in-place into at most max_args tokens.
 *
 * Tokens are separated by spaces, honouring quotes: '...' and "..." group
 * a run (a space inside a quote does not split) and the quote characters
 * are removed.  Variable expansion has already happened upstream, so quotes
 * here are purely word-splitting + literal removal.  Compaction is in-place
 * (the write cursor never overtakes the read cursor -- only the two quote
 * bytes per run are dropped).  Returns the number of tokens found.
 * --------------------------------------------------------------------------- */
int shell_parse(char *line, char **argv, int max_args)
{
    int argc = 0;
    char *p = line;

    while (argc < max_args) {
        /* Skip leading spaces. */
        while (*p == ' ')
            p++;

        if (!*p)
            break;

        argv[argc++] = p;

        char *w = p;                 /* compacted write cursor */
        while (*p && *p != ' ') {
            if (*p == '\'') {
                p++;
                while (*p && *p != '\'') *w++ = *p++;
                if (*p == '\'') p++;
            } else if (*p == '"') {
                p++;
                while (*p && *p != '"') *w++ = *p++;
                if (*p == '"') p++;
            } else {
                *w++ = *p++;
            }
        }

        char term = *p;              /* delimiter (space) or NUL */
        *w = '\0';                   /* terminate compacted token (w <= p) */
        if (term) p++;               /* step over the delimiter */
    }

    return argc;
}

/* ---------------------------------------------------------------------------
 * Command dispatch – module table pattern.
 *
 * Each category file exports a NULL-name-terminated shell_cmd_entry_t[].
 * To add a new command: add it to the appropriate category file's table.
 * To add a new category: create a new file and add its table pointer here.
 * --------------------------------------------------------------------------- */

static const shell_cmd_entry_t * const cmd_modules[] = {
    man_cmds,
    help_cmds,
    display_cmds,
    system_cmds,
    disk_cmds,
    fs_cmds,
    apps_cmds,
    script_cmds,
    net_cmds,
    NULL,
};

/* Try to exec at `path`; if that fails, try with ".elf" appended.  Returns
 * 1 if a binary was launched, 0 otherwise.  Used by both the path-prefix
 * branch (./foo, /apps/foo) and the PATH lookup. */
static int try_exec_path(const char *path, int argc, char **argv)
{
    static char with_ext[VFS_PATH_MAX];
    if (vfs_file_exists(path)) {
        shell_exec_elf(path, argc, argv);
        return 1;
    }
    size_t plen = strlen(path);
    if (plen + 4 >= VFS_PATH_MAX)
        return 0;
    strncpy(with_ext, path, VFS_PATH_MAX - 1);
    strncpy(with_ext + plen, ".elf", 5);
    if (vfs_file_exists(with_ext)) {
        shell_exec_elf(with_ext, argc, argv);
        return 1;
    }
    return 0;
}

/* Repaint the focused VT's backing grid to the framebuffer.  Called
 * after any command that may have painted directly to the FB (vix, any
 * ELF launched via exec) so the shell's accumulated output comes back
 * immediately instead of staying blank until the next keystroke. */
static void shell_restore_screen(void)
{
    if (!vesa_tty_is_ready())
        return;
    /* Re-apply the per-VT colour scheme first so vt->fg/bg are back at
     * the values the operator expects.  Fullscreen apps (kernel-builtin
     * vix, ring-3 maktop/clock) leave vt->fg/bg pointed at whatever
     * their last cell painted with; without this the next prompt would
     * inherit that palette.  This is the VT-layer's job, not the
     * application's. */
    int tty = 0;
    task_t *t = task_current();
    if (t && t->tty >= 0 && t->tty < 4) tty = t->tty;
    shell_apply_scheme_for_tty(tty);
    vt_buf_t *vt = vtty_buf_current();
    if (vt) vesa_tty_paint_buf(vt);
}

int shell_dispatch_argv(int argc, char **argv)
{
    for (int m = 0; cmd_modules[m]; m++) {
        for (int i = 0; cmd_modules[m][i].name; i++) {
            if (strcmp(cmd_modules[m][i].name, argv[0]) == 0) {
                cmd_modules[m][i].fn(argc, argv);
                if (cmd_modules[m][i].fullscreen)
                    shell_restore_screen();
                return 1;
            }
        }
    }

    /* Path-style invocation: `/abs/path[.elf]` or `./relative[.elf]`.
     * Resolved by the VFS so `./foo` is interpreted relative to the CWD.
     * Bash-style auto-detect: peek the file's first 4 bytes for the ELF
     * magic (0x7F 'E' 'L' 'F').  Match → exec; mismatch → script
     * interpreter regardless of extension.  Falls back to the older
     * `.sh`-suffix check if we can't open / read enough bytes (e.g. when
     * the path-as-typed doesn't exist but `.elf`-appended does). */
    const char *cmd = argv[0];
    if (cmd[0] == '/' || (cmd[0] == '.' && cmd[1] == '/')) {
        unsigned char magic[4] = {0};
        uint32_t got = 0;
        int looks_elf = 0;
        int peeked = 0;
        if (vfs_file_exists(cmd) &&
            vfs_read_file(cmd, magic, sizeof magic, &got) == 0 && got >= 4) {
            peeked = 1;
            looks_elf = (magic[0] == 0x7F && magic[1] == 'E' &&
                         magic[2] == 'L' && magic[3] == 'F');
        }
        if (peeked && !looks_elf) {
            sh_run_file(cmd);
            return 1;
        }
        if (!peeked) {
            /* Legacy fallback for the path-as-typed-missing case. */
            size_t cl = strlen(cmd);
            if (cl > 3 && cmd[cl-3] == '.' && cmd[cl-2] == 's' && cmd[cl-1] == 'h') {
                sh_run_file(cmd);
                return 1;
            }
        }
        if (try_exec_path(cmd, argc, argv)) {
            /* Any ELF could have painted to the FB; restore unconditionally. */
            shell_restore_screen();
            return 1;
        }
        /* Fall through to "Unknown command" - the user explicitly named a
         * path; PATH lookup wouldn't make sense as a fallback. */
        return 0;
    }

    /* PATH lookup: try <dir><cmd>[.elf] for each PATH directory. */
    static char path_buf[VFS_PATH_MAX];
    static char dir_buf[VFS_PATH_MAX];
    for (int p = 0; shell_path_dir(p, dir_buf, sizeof(dir_buf)); p++) {
        size_t dlen = strlen(dir_buf);
        size_t nlen = strlen(argv[0]);
        if (dlen + nlen + 4 >= VFS_PATH_MAX)
            continue;
        strncpy(path_buf, dir_buf, VFS_PATH_MAX - 1);
        strncpy(path_buf + dlen, argv[0], VFS_PATH_MAX - 1 - dlen);
        path_buf[dlen + nlen] = '\0';
        if (try_exec_path(path_buf, argc, argv)) {
            shell_restore_screen();
            return 1;
        }
    }

    /* makbox multicall fallback: only for the applets makbox actually
     * owns (busybox-style fs utilities).  Anything else falls through to
     * the shell's "unknown command" path -- we don't want random typos
     * routed into makbox just to have it print its usage banner. */
    static const char *MAKBOX_APPLETS[] = {
        "ls", "cat", "cmp", "cp", "mv", "rm", "mkdir", "rmdir", "echo", "pwd", NULL
    };
    int is_makbox_applet = 0;
    for (int a = 0; MAKBOX_APPLETS[a]; a++) {
        if (strcmp(argv[0], MAKBOX_APPLETS[a]) == 0) { is_makbox_applet = 1; break; }
    }
    if (is_makbox_applet) {
        static char makbox_argv0[] = "makbox";
        for (int p = 0; shell_path_dir(p, dir_buf, sizeof(dir_buf)); p++) {
            size_t dlen = strlen(dir_buf);
            if (dlen + sizeof(makbox_argv0) >= VFS_PATH_MAX)
                continue;
            strncpy(path_buf, dir_buf, VFS_PATH_MAX - 1);
            strncpy(path_buf + dlen, makbox_argv0, VFS_PATH_MAX - 1 - dlen);
            path_buf[dlen + sizeof(makbox_argv0) - 1] = '\0';

            /* Build new argv: [makbox, <original argv[0]>, <original args...>]. */
            char *new_argv[SHELL_MAX_ARGS + 1];
            int new_argc = 0;
            new_argv[new_argc++] = makbox_argv0;
            for (int i = 0; i < argc && new_argc < SHELL_MAX_ARGS + 1; i++)
                new_argv[new_argc++] = argv[i];

            if (try_exec_path(path_buf, new_argc, new_argv)) {
                shell_restore_screen();
                return 1;
            }
        }
    }

    return 0;
}

/* ---------------------------------------------------------------------------
 * shell_print_prompt – print the interactive prompt showing the VFS CWD.
 *
 * Format:  root@makar:/apps# 
 * --------------------------------------------------------------------------- */
static void shell_print_prompt(void)
{
    /* Reassert the per-VT colour scheme on every prompt.  The terminal
     * colour is global VGA state -- any error path, builtin, or
     * cross-VT switch that mutated it would otherwise bleed into the
     * next user-visible line.  Touching it here once per REPL turn
     * means the VT layer owns its palette and no individual command
     * has to clean up after itself. */
    int tty = 0;
    task_t *t = task_current();
    if (t && t->tty >= 0 && t->tty < 4) tty = t->tty;
    shell_apply_scheme_for_tty(tty);

    /* Guarantee the prompt starts on a fresh line.  Some ELFs exit without
     * terminating their last line of output, which would otherwise glue
     * "root@makar ..." onto the tail of the program's output. */
    uint32_t cur_col = vesa_tty_is_ready() ? vesa_tty_get_col()
                                           : (uint32_t)t_column;
    if (cur_col != 0) t_putchar('\n');

    const char *user = auth_current_user();
    if (!user || !*user) user = SHELL_USERNAME;
    t_writestring(user);
    t_writestring("@" SHELL_HOSTNAME ":");
    t_writestring(vfs_getcwd());
    /* root -> '#', any other user -> '$' (standard sh convention). */
    t_writestring(strcmp(user, "root") == 0 ? "# " : "$ ");
}

/* ---------------------------------------------------------------------------
 * shell_run – infinite REPL loop.  Never returns.
 * --------------------------------------------------------------------------- */
int shell_enter_slot(int with_loading_screen)
{
    /* Shell tasks ignore SIGINT.  Ctrl+C at the prompt is meant to abort
     * the current input line, not terminate the shell -- the kernel
     * delivers SIGINT to the focused task on every Ctrl+C and the
     * default action is terminate, so without this the shell would die
     * the moment the user pressed Ctrl+C.  The 0x03 byte arrives via
     * the keyboard ring and shell_readline handles it cooperatively. */
    sig_set_handler(task_current(), SIGINT, SIG_IGN);

    /* Mark unkillable so maktop / `kill` / SIGKILL from any other
     * source can't terminate a shell: the shell pool is created once
     * at boot and a dead shell leaves its VT permanently unusable.
     * User handlers (sys_signal) still run; only the kernel-driven
     * default-terminate / SIGKILL path is gated. */
    task_current()->unkillable = 1;

    int slot = vtty_register();
    if (slot < 0) return -1;

    if (!with_loading_screen) {
        /* Rescue path: no loading screen, no ktest_bg wait.  The
         * operator booted into rescue *because* something's broken;
         * the priority is a prompt now, not a polished splash. */
        shell_apply_scheme_for_tty(slot);
        shell_clear_screen();
        return slot;
    }

    if (slot == 0) {
        /* Boot scheme during the loading screen: keep the classic
         * white-on-blue Medli look (it's what the splash + logo are
         * tuned for).  The per-VT scheme is applied later, just before
         * the REPL takes over. */
        terminal_set_colorscheme(SHELL_COLOR_VGA);

        /* Keep background ktest text off the framebuffer for the loading screen
         * (it draws the bar via vesa_tty_put_at, which is unaffected).  Verbose
         * boot wants the boot log shown, so it leaves painting enabled. */
        if (!g_verbose_boot) g_boot_loading = 1;

        /* Hide the tmux-style VT status bar for the duration of the
         * loading screen: nothing's registered yet on most slots, and
         * the half-populated bar looks broken next to the logo + bar
         * progress.  Restored just before the REPL takes over. */
        vesa_tty_set_status_visible(0);

        /* Loading screen: render a progress bar that fills as bg ktest
         * completes each suite.  The wait is OUTSIDE the VESA conditional so
         * the VGA fallback also blocks the REPL until ktest_bg_done = 1.
         * On VESA we draw a 30-cell ASCII bar two rows below the logo; on
         * VGA we just yield silently (progress prints already go to serial
         * via ktest_bg_task's RUN macro).
         *
         * `verbose` boot skips the splash/bar entirely: the boot log left on
         * screen (and ktest output) stays visible while we still wait for
         * ktest_bg_done below. */
        if (!g_verbose_boot && vesa_tty_is_ready()) {
            vesa_tty_setcolor(SHELL_FG_RGB, SHELL_BG_RGB);
            vesa_tty_clear();
            vesa_blit_logo(SHELL_FG_RGB, SHELL_BG_RGB);

            const uint32_t bar_width = 30;
            const uint32_t bar_row   = vesa_tty_get_rows() - 3;
            uint32_t cols     = vesa_tty_get_cols();
            uint32_t bar_col  = (cols > bar_width + 2) ?
                                 (cols - bar_width - 2) / 2 : 0;

            /* Draw the empty frame once. */
            vesa_tty_put_at('[', bar_col, bar_row);
            for (uint32_t i = 0; i < bar_width; i++)
                vesa_tty_put_at('.', bar_col + 1 + i, bar_row);
            vesa_tty_put_at(']', bar_col + 1 + bar_width, bar_row);

            uint32_t last_filled = 0;
            uint32_t spinner_tick = 0;
            while (!ktest_bg_done) {
                int done  = ktest_bg_completed;
                int total = ktest_bg_total > 0 ? ktest_bg_total : 1;
                if (done > total) done = total;
                uint32_t filled = (uint32_t)((done * (int)bar_width) / total);
                while (last_filled < filled) {
                    vesa_tty_put_at('#',
                                    bar_col + 1 + last_filled, bar_row);
                    last_filled++;
                }
                /* Tiny spinner inside the right bracket so the screen looks
                 * alive even between suites. */
                static const char frames[] = { '|', '/', '-', '\\' };
                vesa_tty_put_at(frames[(spinner_tick / 6) & 3],
                                bar_col + 1 + bar_width + 2, bar_row);
                spinner_tick++;
                task_yield();
            }
            /* Fill the bar completely on success. */
            while (last_filled < bar_width) {
                vesa_tty_put_at('#', bar_col + 1 + last_filled, bar_row);
                last_filled++;
            }
            vesa_tty_put_at(' ', bar_col + 1 + bar_width + 2, bar_row);
            vesa_tty_clear();
        }

        /* Belt-and-braces wait for the VGA fallback path (and to cover the
         * fallthrough from the VESA branch above without re-checking). */
        while (!ktest_bg_done)
            task_yield();
        while (keyboard_poll()) {}
        g_boot_loading = 0;   /* loading over -- framebuffer text painting resumes */

        /* Loading is over.  Enable the kernel status bar (statusbar_task
         * owns the bottom row from here on); Alt+F5 toggles it off. */
        vesa_tty_set_status_visible(1);

        /* Switch into this VT's per-VT palette and clear so the banner
         * prints on the VT's bg colour (the loading screen left the FB
         * filled with Medli white-on-blue; without re-clearing, that
         * blue bleeds through any rows the banner doesn't cover).
         * Linux VT semantics: clear-on-init uses the current VT's bg. */
        shell_clear_screen();

        t_writestring("Makar " MAKAR_VERSION "\n");
        t_writestring("Type 'help' for commands, 'about' for credits.\n");
        t_writestring("Welcome back, " SHELL_USERNAME "!\n\n");

    } else {
        /* Non-primary TTYs: wait for bg tests, then poll until this slot
         * gains focus (vtty_switch sets vtty_current and sends KEY_FOCUS_GAIN).
         * Polling avoids a blocking keyboard_getchar() before ktest completes. */
        while (!ktest_bg_done)
            task_yield();
        while (!vtty_is_focused())
            task_yield();
        /* Apply this VT's per-VT colour scheme + clear on first focus.
         * This branch runs ONCE per VT (when the VT first becomes
         * focused after boot); subsequent Alt+Fn round-trips don't
         * re-enter this code, so VT content survives focus switches.
         * The clear here is what establishes the VT's bg colour --
         * Linux VT semantics: empty cells show the VT's bg, not
         * whatever pixels happened to be on the framebuffer before. */
        shell_clear_screen();
        /* Do NOT drain the input ring here.  The user may have typed a key
         * the same instant they hit Alt+Fn (an injected key burst or a
         * fast typist on real hardware) - draining would swallow that first
         * keystroke.  shell_readline's KEY_FOCUS_GAIN handler drops the
         * sentinel byte cleanly; any real chars that arrived alongside it
         * stay queued for the readline loop. */
    }

    return slot;
}

static void shell_name_current_maksh(int n)
{
    task_t *cur = task_current();
    if (!cur) return;
    const char prefix[] = "mak.sh";
    uint32_t o = 0;
    while (prefix[o] && o + 1 < sizeof(cur->name_buf)) {
        cur->name_buf[o] = prefix[o];
        o++;
    }
    char digits[12];
    int dn = 0;
    if (n == 0) digits[dn++] = '0';
    while (n && dn < (int)sizeof(digits)) {
        digits[dn++] = (char)('0' + (n % 10));
        n /= 10;
    }
    while (dn > 0 && o + 1 < sizeof(cur->name_buf))
        cur->name_buf[o++] = digits[--dn];
    cur->name_buf[o] = '\0';
    cur->name = cur->name_buf;
}

int shell_enter_makmux_slot(int focus_new)
{
    sig_set_handler(task_current(), SIGINT, SIG_IGN);
    task_current()->unkillable = 1;

    int slot = vtty_register();
    if (slot < 0) return -1;

    shell_name_current_maksh(slot + 1);
    vesa_tty_set_status_visible(1);

    if (focus_new)
        vtty_switch(slot);

    while (!vtty_is_focused())
        task_yield();

    /* Clear the VT buffer and repaint via vesa_tty_paint_buf rather than
     * calling shell_clear_screen() (which calls vesa_tty_clear → vesa_clear,
     * wiping the full framebuffer including the makmux status-bar row).
     * vesa_tty_paint_buf only covers rows 0..vt->rows-1 so the status row
     * is preserved.  Apply the per-VT palette first so the clear cells carry
     * the right background colour. */
    int _tty = task_current() ? task_current()->tty : 0;
    if (_tty < 0) _tty = 0;
    shell_apply_scheme_for_tty(_tty);
    if (vesa_tty_is_ready()) {
        vt_buf_t *vt = vtty_buf_current();
        if (vt) {
            vt_clear(vt);
            vesa_tty_paint_buf(vt);
        } else {
            shell_clear_screen();
        }
    } else {
        shell_clear_screen();
    }
    return slot;
}

void shell_enter_root_tty(void)
{
    sig_set_handler(task_current(), SIGINT, SIG_IGN);
    task_current()->unkillable = 1;
    /* Assign the hidden root VT slot so mak.sh0 has a backing buffer that
     * is preserved across makmux sessions.  vtty_register_root() sets
     * tty=VTTY_ROOT_SLOT and gives keyboard focus; it does NOT increment
     * vtty_nslots so this slot stays invisible to Ctrl+Tab and makmux. */
    vtty_register_root();

    terminal_set_colorscheme(SHELL_COLOR_VGA);

    /* GUI boot: the graphical splash (raised in kernel_main the instant the
     * framebuffer settles, then animated to a ~5s floor in shell_login_loop)
     * owns the screen -- skip the text/ASCII loading bar + ktest wait entirely
     * so the desktop boot never flashes the white-on-blue console.  Banners
     * stay suppressed (g_boot_loading was set in the early cmdline peek and is
     * cleared by shell_login_loop after the splash). */
    if (g_boot_gui && !g_verbose_boot) {
        vesa_tty_set_status_visible(0);
        return;
    }

    /* Hold background ktest text off the framebuffer for the loading screen so it
     * can't bleed over the logo/bar (the bar uses vesa_tty_put_at, unaffected).
     * Verbose boot wants the boot log on screen, so it leaves painting enabled. */
    if (!g_verbose_boot) g_boot_loading = 1;
    /* `verbose` boot skips the splash + logo + progress bar entirely so the
     * boot log (and serial ktest output) left on screen stays visible; we still
     * wait for ktest_bg_done below.  This is mak.sh0's loading screen -- the
     * matching gate in shell_enter_slot() only covers the non-root VT slots. */
    if (!g_verbose_boot && vesa_tty_is_ready()) {
        vesa_tty_set_status_visible(0);
        vesa_tty_setcolor(SHELL_FG_RGB, SHELL_BG_RGB);
        vesa_tty_clear();
        vesa_blit_logo(SHELL_FG_RGB, SHELL_BG_RGB);

        const uint32_t bar_width = 30;
        const uint32_t bar_row   = vesa_tty_get_rows() - 3;
        uint32_t cols     = vesa_tty_get_cols();
        uint32_t bar_col  = (cols > bar_width + 2) ?
                             (cols - bar_width - 2) / 2 : 0;

        vesa_tty_put_at('[', bar_col, bar_row);
        for (uint32_t i = 0; i < bar_width; i++)
            vesa_tty_put_at('.', bar_col + 1 + i, bar_row);
        vesa_tty_put_at(']', bar_col + 1 + bar_width, bar_row);

        uint32_t last_filled = 0;
        uint32_t spinner_tick = 0;
        while (!ktest_bg_done) {
            int done  = ktest_bg_completed;
            int total = ktest_bg_total > 0 ? ktest_bg_total : 1;
            if (done > total) done = total;
            uint32_t filled = (uint32_t)((done * (int)bar_width) / total);
            while (last_filled < filled) {
                vesa_tty_put_at('#', bar_col + 1 + last_filled, bar_row);
                last_filled++;
            }
            static const char frames[] = { '|', '/', '-', '\\' };
            vesa_tty_put_at(frames[(spinner_tick / 6) & 3],
                            bar_col + 1 + bar_width + 2, bar_row);
            spinner_tick++;
            task_yield();
        }
        while (last_filled < bar_width) {
            vesa_tty_put_at('#', bar_col + 1 + last_filled, bar_row);
            last_filled++;
        }
        vesa_tty_put_at(' ', bar_col + 1 + bar_width + 2, bar_row);
    }

    while (!ktest_bg_done)
        task_yield();
    while (keyboard_poll()) {}
    g_boot_loading = 0;   /* loading over -- framebuffer text painting resumes */

    /* Boot splash done: enable the kernel status bar (statusbar_task owns
     * the bottom row from here; Alt+F5 toggles it). */
    vesa_tty_set_status_visible(1);
    terminal_set_colorscheme(SHELL_COLOR_VGA);
    /* Verbose boot leaves the boot log on screen (the login prompt prints
     * below it); normal boot clears the splash to the VT background first. */
    if (!g_verbose_boot) {
        if (vesa_tty_is_ready()) {
            vesa_tty_setcolor(SHELL_FG_RGB, SHELL_BG_RGB);
            vesa_tty_clear();
        } else {
            t_fill(SHELL_COLOR_VGA);
        }
    }
    /* Boot splash ends here; the login prompt follows in shell_login_loop. */
}

/*
 * shell_login_loop – mak.sh0 session manager.
 *
 * Called once after shell_enter_root_tty() has shown the boot splash and
 * loading bar.  Runs the Medli/Makar login flow (Linux-style: authenticate
 * first, then hand off to the shell) and restarts it whenever the user
 * types `exit` or Ctrl-D in their session.
 *
 * Only mak.sh0 calls this.  mak.sh1–4 (spawned by makmux) exit normally
 * without re-authentication.
 */
void shell_login_loop(void)
{
    int first_boot = 1;
    for (;;) {
        /* gui_login: with a GUI session, gui.elf draws its OWN graphical login
         * (do_login -> SYS_LOGIN), so the kernel must NOT show the text
         * login_screen or insist on a pre-authenticated user.  Otherwise the
         * normal text-login getty flow applies.
         *
         * g_gui_session tracks whether the *current* session is GUI or CLI
         * (init = autoboot=gui; set to 1 when the GUI registers, 0 on Exit to
         * Shell / SYS_GUI_CLOSE).  So a GUI Log Off re-shows the GUI login,
         * while a `logout` typed at the CLI after Exit to Shell re-shows the
         * text login -- "logout where you are". */
        if (first_boot) g_gui_session = g_boot_gui;
        int gui_login = 0;

        if (g_gui_session) {
            /* The GUI owns authentication.  Autologin only on first boot
             * (cmdline autologin=<user> / /etc/autologin); if that doesn't sign
             * anyone in, hand off to the GUI login.  On re-login (after Log Off)
             * always show the GUI login. */
            int authed = 0;
            if (first_boot)
                authed = auth_try_autologin(g_autologin_user[0] ? g_autologin_user : (const char *)0);
            gui_login = !authed;
            if (gui_login) auth_clear_user();   /* drop the default user; GUI sets the real one */
        } else {
            /* --- Authenticate (text getty) ---
             * Initial boot: require login only on an installed system (not live,
             * disk rootfs, /etc/shadow present).  Re-login: always prompt. */
            if (first_boot) {
                if (!g_live_boot && vfs_rootfs_is_disk() && vfs_file_exists("/etc/shadow")) {
                    if (!auth_try_autologin(g_autologin_user[0] ? g_autologin_user : (const char *)0))
                        login_screen();
                }
            } else {
                login_screen();
            }
            /* Invariant: never start a text shell without an authenticated user. */
            const char *u = auth_current_user();
            while (!u || !u[0]) { login_screen(); u = auth_current_user(); }
        }
        first_boot = 0;

        /* --- Session start ---
         * GUI mode: a graphical VGA splash (disc emblem + MAKAR wordmark + a
         * loading bar that tracks the background ktest suite) instead of the
         * text banner -- no console banner, no visible ktests; gui.elf paints
         * over it.  g_boot_loading gates stray framebuffer text meanwhile.
         * Otherwise: the classic build-info banner. */
        if (g_gui_session && !g_verbose_boot && vesa_tty_is_ready()) {
            g_boot_loading = 1;
            vesa_draw_splash(0xEAF0E0u, 0x0E1512u);
            /* Hold the splash a Windows-ish minimum (~5s) for a polished boot,
             * even when the background self-tests finish in a fraction of that
             * on a fast host.  Ease the bar by whichever is further along --
             * real test progress or elapsed time toward the floor -- and only
             * dismiss once BOTH the tests are done and the floor has elapsed. */
            /* No artificial floor: the background self-tests take long enough to
             * make the splash feel real on their own.  Track their real progress
             * and dismiss the instant they finish. */
            for (;;) {
                int      kt = ktest_bg_total > 0 ? ktest_bg_total : 1;
                uint32_t f = (uint32_t)ktest_bg_completed * 1000u / (uint32_t)kt;
                if (ktest_bg_done) break;
                if (f > 999u) f = 999u;          /* hold just under full until done */
                vesa_splash_progress((int)f, 1000);
                task_yield();
            }
            vesa_splash_progress(1, 1);
            g_boot_loading = 0;
        } else {
            terminal_set_colorscheme(SHELL_COLOR_VGA);
            if (vesa_tty_is_ready()) {
                vesa_tty_setcolor(SHELL_FG_RGB, SHELL_BG_RGB);
                vesa_tty_clear();
            } else {
                t_fill(SHELL_COLOR_VGA);
            }
            t_writestring("Makar " MAKAR_VERSION "\n");
            t_writestring("Type 'help' for commands, 'about' for credits.\n");
            if (!g_live_boot && vfs_rootfs_is_disk() && vfs_file_exists("/etc/shadow")) {
                t_writestring("Welcome back, ");
                t_writestring(auth_current_user());
                t_writestring("!\n\n");
            } else {
                t_writestring("Welcome, user@makar! (live session)\n\n");
            }
        }

        /* --- Ensure the login user's home directory exists ---
         * The login shell cd's into HOME on startup; create it here on a
         * writable rootfs so that lands somewhere real.  root -> /root,
         * everyone else -> /home/<user>.  No-op on a read-only (live ISO)
         * rootfs, where the shell stays at '/' instead. */
        if (vfs_rootfs_is_disk()) {
            const char *u = auth_current_user();
            if (u && strcmp(u, "root") == 0) {
                if (!vfs_file_exists("/root")) vfs_mkdir("/root");
            } else if (u && *u) {
                if (!vfs_file_exists("/home")) vfs_mkdir("/home");
                char home_path[VFS_PATH_MAX];
                size_t hi = 0;
                const char *hp = "/home/";
                while (*hp && hi < sizeof(home_path) - 1) home_path[hi++] = *hp++;
                while (*u && hi < sizeof(home_path) - 1) home_path[hi++] = *u++;
                home_path[hi] = '\0';
                if (!vfs_file_exists(home_path)) vfs_mkdir(home_path);
            }
        }

        /* --- Spawn sh.elf --login --user=<name> --- */
        {
            /* Build --user=<name> into a stack buffer so it outlives the call.
             * For the GUI login (no one authenticated yet) pass the configured
             * autologin user as the *suggested* name so the graphical login can
             * pre-fill it -- respecting autologin=<user> without hardcoding. */
            static char user_arg[48];
            const char *u = (gui_login && g_autologin_user[0])
                          ? g_autologin_user : auth_current_user();
            size_t i = 0;
            const char *pfx = "--user=";
            while (*pfx) user_arg[i++] = *pfx++;
            while (*u && i < sizeof(user_arg) - 1) user_arg[i++] = *u++;
            user_arg[i] = '\0';

            /* On a live boot the rootfs may be the installed HDD, whose
             * /apps/sh.elf is stale.  Always run from the CD-ROM when live
             * so the session uses the current build. */
            const char *sh_path = g_live_boot && vfs_file_exists("/mnt/cdrom/apps/sh.elf")
                                  ? "/mnt/cdrom/apps/sh.elf"
                                  : "/apps/sh.elf";

            /* `gui` on the cmdline -> tell the login shell to auto-launch the
             * GUI desktop after sourcing rc.  Running it *inside* the session
             * (rather than exec'ing gui.elf directly) keeps this sh.elf as the
             * GUI's parent, so Log Off / exit hands control back here cleanly. */
            const char *argv[5];
            int ac = 0;
            argv[ac++] = "sh.elf";
            argv[ac++] = "--login";
            argv[ac++] = user_arg;
            if (g_gui_session)
                argv[ac++] = gui_login ? "--autostart=gui-login" : "--autostart=gui";
            argv[ac] = NULL;
            shell_exec_elf(sh_path, ac, (char **)argv);
        }

        /* shell_exec_elf blocks until the child dies, then returns here.
         * The session has ended (logout / exit), so clear the current user --
         * the next iteration shows the login prompt and won't start a shell
         * until someone authenticates. */
        auth_clear_user();

        /* Drain any stale keyboard input before the next login attempt. */
        while (keyboard_poll()) {}

        /* Repaint a clean login backdrop (login_screen does its own clear,
         * but a brief visual "session ended" is cleaner). */
        if (vesa_tty_is_ready()) {
            vesa_tty_setcolor(SHELL_FG_RGB, SHELL_BG_RGB);
            vesa_tty_clear();
        }
    }
}

/*
 * shell_run -- in-kernel rescue shell REPL.  Called only when
 * shell=rescue is on the kernel cmdline (or as the per-VT fallback
 * when /apps/sh.elf fails to exec).  Skips the boot loading screen
 * (rescue path = recovery, prompt-now-please semantics) and runs the
 * legacy kernel-shell REPL.
 */
void shell_run(void)
{
    /* static: only one in-kernel shell ever runs, and 4 KiB is a large slice
     * of the kernel stack to hold across every command. */
    static char buf[SHELL_MAX_INPUT];
    char *argv[SHELL_MAX_ARGS];

    int slot = shell_enter_slot(0);   /* 0 = no loading screen */
    if (slot < 0) {
        Serial_WriteString("shell_run: vtty_register failed\n");
        for (;;) task_yield();
    }

    t_writestring("Makar rescue shell (in-kernel).\n");
    t_writestring("Type 'help' for commands; 'exec /apps/sh.elf' for the userspace shell.\n\n");

    while (1) {
        shell_print_prompt();
        shell_readline(buf, SHELL_MAX_INPUT);

        /* !! - recall and re-execute the most recent history entry. */
        if (strcmp(buf, "!!") == 0) {
            const char *prev = history_get(0);
            if (!prev || !*prev) {
                t_setcolor(SHELL_ERROR_COLOR_VGA);
                t_writestring("!!: no previous command\n\n");
                /* Reapply per-VT scheme rather than the medli default --
                 * SHELL_COLOR_VGA is white-on-blue and would clobber
                 * the focused VT's palette. */
                { int tty = 0; task_t *tc = task_current();
                  if (tc && tc->tty >= 0 && tc->tty < 4) tty = tc->tty;
                  shell_apply_scheme_for_tty(tty); }
                continue;
            }
            strncpy(buf, prev, SHELL_MAX_INPUT - 1);
            buf[SHELL_MAX_INPUT - 1] = '\0';
            t_writestring(buf);
            t_writestring("\n");
        }

        history_push(buf);

        /* Scripting: detect NAME=value first (no command dispatch).
         * Then $VAR expansion before parse so all downstream paths
         * (globs, dispatch, fallbacks) see expanded text uniformly. */
        if (sh_try_assign(buf))
            continue;
        static char expanded_buf[SHELL_MAX_INPUT];
        if (sh_expand(buf, expanded_buf, sizeof(expanded_buf)) == 0) {
            strncpy(buf, expanded_buf, SHELL_MAX_INPUT - 1);
            buf[SHELL_MAX_INPUT - 1] = '\0';
        }

        int argc = shell_parse(buf, argv, SHELL_MAX_ARGS);
        if (argc == 0)
            continue;

        /* Expand wildcards (*, ?) against the VFS.  Storage arena lives on
         * this stack frame so expanded tokens are valid until the next
         * REPL iteration.  Large enough for ~32 typical-length paths. */
        static char glob_buf[1024];
        argc = shell_expand_globs(argc, argv, SHELL_MAX_ARGS,
                                  glob_buf, sizeof(glob_buf));

        if (!shell_dispatch_argv(argc, argv)) {
            t_setcolor(SHELL_ERROR_COLOR_VGA);
            t_writestring("Unknown command '");
            t_writestring(argv[0]);
            t_writestring("' - try 'lsman'.\n\n");
            /* shell_print_prompt reapplies the per-VT scheme; no need
             * to fall back to SHELL_COLOR_VGA here. */
        }
    }
}
