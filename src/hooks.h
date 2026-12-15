#ifndef SUBHURD_INIT_HOOKS_H
#define SUBHURD_INIT_HOOKS_H

/* Boot-time hook editors and translator records (hooks.c), plus the
   init-wide diagnostic logger.  All run pre-proc in the guest. */

void console (const char *fmt, ...);
void set_socket_translators (void);
void install_procfs_record (void);
void strip_eth0m_record (void);
void ensure_hostkey_hook (void);
void ensure_pfinet_hook (void);
void ensure_ssh_probe_removed (void);
void ensure_bash_as_sh (void);
void rm_ssh_host_keys (void);

#endif
