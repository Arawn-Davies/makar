/* Makar's choices for Dropbear (vendor/dropbear/src/default_options.h). */

#define DROPBEAR_PATH_SSH_PROGRAM "/apps/ssh.elf"
#define DEFAULT_PATH              "/apps:/bin"
#define DEFAULT_ROOT_PATH         "/apps:/bin"

/* The server's own files, in the one directory only root can open. */
#define DROPBEAR_PIDFILE    "/root/.sshd.pid"
#define RSA_PRIV_FILENAME     "/root/.sshd_rsa_key"
#define ECDSA_PRIV_FILENAME   "/root/.sshd_ecdsa_key"
#define ED25519_PRIV_FILENAME "/root/.sshd_ed25519_key"

#define DO_MOTD 0

/* These need Unix-domain sockets. */
#define DROPBEAR_CLI_AGENTFWD       0
#define DROPBEAR_SVR_AGENTFWD       0
#define DROPBEAR_SVR_LOCALSTREAMFWD 0
#define DROPBEAR_SVR_REMOTESTREAMFWD 0

/* No fexecve, and no address randomisation for it to renew. */
#define DROPBEAR_REEXEC     0
#define DROPBEAR_SFTPSERVER 0
#define INETD_MODE          0
