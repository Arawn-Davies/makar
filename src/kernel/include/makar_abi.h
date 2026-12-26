#ifndef _MAKAR_ABI_H
#define _MAKAR_ABI_H

/*
 * makar_abi.h -- the typed syscall ABI shared by the kernel (<kernel/syscall.h>)
 * and userspace (src/userspace/syscall.h): the flags + structs that both sides
 * must agree on byte-for-byte.  Was duplicated and "must match" by hand.
 *
 * Plain integer types only (unsigned int / unsigned short / int) -- NOT the
 * <stdint.h> uint32_t/uint16_t -- so the header is usable under the userspace
 * -nostdinc build.  On i386 these are layout-identical to the fixed-width types
 * the kernel previously used (int==int32_t, short==int16_t).  Per-struct guards
 * let this coexist with either side's leftover definitions.
 */

/* clockid_t values for SYS_CLOCK_GETTIME. */
#define CLOCK_REALTIME  0   /* Wall clock from CMOS RTC, seconds since 1970 */
#define CLOCK_MONOTONIC 1   /* PIT-derived uptime, never jumps backwards    */

#ifndef _MAKAR_STRUCT_TIMEVAL_DEFINED
#define _MAKAR_STRUCT_TIMEVAL_DEFINED
struct timeval  { int tv_sec; int tv_usec; };
#endif
#ifndef _MAKAR_STRUCT_TIMESPEC_DEFINED
#define _MAKAR_STRUCT_TIMESPEC_DEFINED
struct timespec { int tv_sec; int tv_nsec; };
#endif

/* fcntl cmd values (Linux i386 ABI subset). */
#define F_DUPFD  0
#define F_GETFD  1
#define F_SETFD  2
#define F_GETFL  3
#define F_SETFL  4
#define F_DUPFD_CLOEXEC 1030
#define FD_CLOEXEC 1

/* open() flags -- low 2 bits are the access mode; the rest are status flags.
 * Values mirror the Linux i386 ABI. */
#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_ACCMODE 3       /* mask: (flags & O_ACCMODE) is the access mode */
#define O_CREAT   0100    /* create file if it doesn't exist              */
#define O_EXCL    0200    /* with O_CREAT: fail if it exists              */
#define O_NOCTTY  0400    /* don't make it the controlling terminal       */
#define O_TRUNC   01000   /* truncate to zero length on open              */
#define O_APPEND  02000   /* writes always land at end                    */
#define O_NONBLOCK 04000  /* return -EAGAIN instead of waiting            */
#define O_DIRECTORY 0200000 /* fail unless it is a directory               */
#define O_CLOEXEC 02000000 /* close on execve                             */

/* one screen cell passed to SYS_PUTCH_AT; clr is a VGA attribute byte. */
#ifndef _MAKAR_TTY_CELL_DEFINED
#define _MAKAR_TTY_CELL_DEFINED
typedef struct { unsigned char col, row, ch, clr; } tty_cell_t;
#endif

/* struct stat -- Linux i386 layout (the 32-bit stat, not stat64).  Fields the
 * filesystems can't populate are zero-filled by SYS_STAT / SYS_FSTAT. */
#ifndef _MAKAR_STRUCT_STAT_DEFINED
#define _MAKAR_STRUCT_STAT_DEFINED
struct stat {
    unsigned int   st_dev;
    unsigned int   st_ino;
    unsigned short st_mode;
    unsigned short st_nlink;
    unsigned short st_uid;
    unsigned short st_gid;
    unsigned int   st_rdev;
    unsigned int   st_size;
    unsigned int   st_blksize;
    unsigned int   st_blocks;
    unsigned int   st_atime;
    unsigned int   st_atime_nsec;
    unsigned int   st_mtime;
    unsigned int   st_mtime_nsec;
    unsigned int   st_ctime;
    unsigned int   st_ctime_nsec;
    unsigned int   __unused4;
    unsigned int   __unused5;
};
#endif

/* file-type bits in st_mode (octal, matching Linux/POSIX). */
#define S_IFMT   0170000
#define S_IFREG  0100000
#define S_IFDIR  0040000
#define S_IFCHR  0020000
#define S_IFBLK  0060000
#define S_IFIFO  0010000
#define S_IFLNK  0120000
#define S_IFSOCK 0140000

/* index-addressed dirent for SYS_READDIR.  Stable shape for both sides; the
 * name buffer is sized for the longest VFS path component. */
#define DIRENT_NAME_MAX 256
#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8
#ifndef _MAKAR_STRUCT_DIRENT_DEFINED
#define _MAKAR_STRUCT_DIRENT_DEFINED
struct dirent {
    unsigned int   d_ino;       /* synthetic; same FNV-1a as stat */
    unsigned char  d_type;      /* DT_REG / DT_DIR / DT_UNKNOWN    */
    unsigned char  __pad[3];
    char           d_name[DIRENT_NAME_MAX];
};
#endif

/* ------------------------------------------------------------------------
 * Installer ABI -- shared by the in-kernel install engine (installer.c) and the
 * GUI installer client (mxinstall.elf), driven via SYS_INSTALL_EXEC.
 * ------------------------------------------------------------------------ */
#define INSTALL_FS_EXT2    0
#define INSTALL_FS_FAT32   1
#define INSTALL_MAX_DRIVES 4

#ifndef _MAKAR_STRUCT_INSTALL_DEFINED
#define _MAKAR_STRUCT_INSTALL_DEFINED
typedef struct {
    unsigned char drive;          /* IDE drive index (target) */
    unsigned char fs;             /* INSTALL_FS_EXT2 / INSTALL_FS_FAT32 (data part) */
    unsigned char install_docs;   /* copy /docs */
    unsigned char install_src;    /* copy /src  */
    char          hostname[64];   /* "" -> "makar" */
    char          autologin[64];  /* "" -> none */
    char          root_pw[128];   /* "" -> leave root password unset */
    char          user_name[64];  /* "" -> no extra user */
    char          user_pw[128];
} install_params_t;

typedef struct {
    int          done;            /* 1 once every tree has been copied */
    unsigned int files;           /* files copied so far */
    unsigned int total;           /* total files to copy (for the % bar) */
    char         current[64];     /* name of the file just copied */
} install_progress_t;

typedef struct {
    unsigned char index;          /* IDE drive index -> install_params_t.drive */
    unsigned int  size_mib;
    char          model[40];
} install_drive_t;
#endif

/* ------------------------------------------------------------------------
 * Sockets -- Linux i386 numbers and layouts.
 * ------------------------------------------------------------------------ */
#define AF_INET        2
#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOCK_NONBLOCK  0x800
#define SOCK_CLOEXEC   0x80000
#define IPPROTO_TCP    6
#define IPPROTO_UDP    17
#define TCP_NODELAY    1

#define MSG_OOB        0x1
#define MSG_PEEK       0x2
#define MSG_DONTWAIT   0x40
#define MSG_WAITALL    0x100
#define MSG_NOSIGNAL   0x4000
#define MSG_FASTOPEN   0x20000000

#define SOL_SOCKET      1
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_BROADCAST    6
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_PRIORITY     12
#define SO_LINGER       13
#define SO_RCVTIMEO     20
#define SO_SNDTIMEO     21
#define SO_ACCEPTCONN   30
#define SO_DOMAIN       39
#define SO_RCVTIMEO_NEW 66    /* 64-bit time, as musl passes it */
#define SO_SNDTIMEO_NEW 67

#ifndef _MAKAR_STRUCT_SOCKADDR_IN_DEFINED
#define _MAKAR_STRUCT_SOCKADDR_IN_DEFINED
struct in_addr { unsigned int s_addr; };         /* IPv4, network byte order */
struct sockaddr_in {
    unsigned short sin_family;                     /* AF_INET                  */
    unsigned short sin_port;                       /* port, network byte order */
    struct in_addr sin_addr;                       /* address, network order   */
    unsigned char  sin_zero[8];                    /* pad to 16 bytes          */
};
#endif

/* ------------------------------------------------------------------------
 * Terminals (SYS_IOCTL) -- Linux i386 layouts and request numbers.
 * ------------------------------------------------------------------------ */
#ifndef _MAKAR_STRUCT_TERMIOS_DEFINED
#define _MAKAR_STRUCT_TERMIOS_DEFINED
#define NCCS 19
struct termios {
    unsigned int  c_iflag, c_oflag, c_cflag, c_lflag;
    unsigned char c_line;
    unsigned char c_cc[NCCS];
};
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
#endif

/* c_cc */
#define VINTR    0
#define VQUIT    1
#define VERASE   2
#define VKILL    3
#define VEOF     4
#define VTIME    5
#define VMIN     6
#define VSTART   8
#define VSTOP    9
#define VSUSP    10
#define VEOL     11
#define VREPRINT 12
#define VWERASE  14
#define VLNEXT   15
/* c_iflag */
#define ISTRIP   0000040
#define INLCR    0000100
#define IGNCR    0000200
#define ICRNL    0000400
#define IXON     0002000
/* c_oflag */
#define OPOST    0000001
#define ONLCR    0000004
/* c_cflag */
#define B38400   0000017
#define CS8      0000060
#define CREAD    0000200
#define HUPCL    0002000
/* c_lflag */
#define ISIG     0000001
#define ICANON   0000002
#define ECHO     0000010
#define ECHOE    0000020
#define ECHOK    0000040
#define ECHONL   0000100
#define NOFLSH   0000200
#define ECHOCTL  0001000
#define ECHOKE   0004000
#define IEXTEN   0100000

#define TCGETS      0x5401
#define TCSETS      0x5402
#define TCSETSW     0x5403
#define TCSETSF     0x5404
#define TCSBRK      0x5409
#define TCXONC      0x540A
#define TCFLSH      0x540B   /* arg: TCIFLUSH, TCOFLUSH or TCIOFLUSH */
#define TIOCSCTTY   0x540E
#define TIOCGPGRP   0x540F
#define TIOCSPGRP   0x5410
#define TIOCOUTQ    0x5411
#define TIOCGWINSZ  0x5413
#define TIOCSWINSZ  0x5414
#define FIONREAD    0x541B
#define FIONBIO     0x5421
#define TIOCNOTTY   0x5422
#define TIOCGSID    0x5429
#define TIOCGPTN    0x80045430
#define TIOCSPTLCK  0x40045431
#define TCIFLUSH    0
#define TCOFLUSH    1
#define TCIOFLUSH   2

/* Network configuration for SYS_NET_CONFIG (Settings > Network).  dhcp != 0
 * requests DHCP and ignores the address fields; otherwise the four dotted-quad
 * octet arrays set a static IPv4 address + DNS server. */
#ifndef _MAKAR_STRUCT_NET_CFG_DEFINED
#define _MAKAR_STRUCT_NET_CFG_DEFINED
typedef struct {
    int           dhcp;
    unsigned char ip[4], mask[4], gw[4], dns[4];
} net_cfg_t;
#endif

#endif /* _MAKAR_ABI_H */
