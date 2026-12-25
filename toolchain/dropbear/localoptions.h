/* Makar's choices for Dropbear (vendor/dropbear/src/default_options.h). */

#define DROPBEAR_PATH_SSH_PROGRAM "/apps/ssh.elf"
#define DEFAULT_PATH              "/apps:/bin"
#define DEFAULT_ROOT_PATH         "/apps:/bin"
#define DROPBEAR_PIDFILE          "/tmp/sshd.pid"

/* These need Unix-domain sockets. */
#define DROPBEAR_CLI_AGENTFWD       0
#define DROPBEAR_SVR_AGENTFWD       0
#define DROPBEAR_SVR_LOCALSTREAMFWD 0

/* No fexecve, and no address randomisation for it to renew. */
#define DROPBEAR_REEXEC     0
#define DROPBEAR_SFTPSERVER 0
#define INETD_MODE          0
