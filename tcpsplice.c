/* tcpsplice: pipe one TCP stream to another.

   Listen mode (persistent subhurds):  tcpsplice -l IP:PORT IP:PORT
   Accepts on the first address and, per connection, connects to the
   second and splices the two streams; connecting per client tolerates
   subhurd reboots.

   Stdio mode (gatekeeper):  tcpsplice IP:PORT
   Connects to IP:PORT and splices the socket with stdin/stdout, so the
   caller's accepted client socket (dup'd onto 0/1) reaches the subhurd
   sshd directly.  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <netdb.h>

static int
connect_to (const char *addr_port)
{
  struct addrinfo hints, *res, *r;
  char host[256], port[16];
  const char *c;
  int fd = -1, s;

  c = strrchr (addr_port, ':');
  if (! c || c == addr_port || strchr (addr_port, ':') != c
      || (size_t) (c - addr_port) >= sizeof host
      || strlen (c + 1) >= sizeof port)
    {
      fprintf (stderr, "tcpsplice: bad address `%s'\n", addr_port);
      return -1;
    }
  memcpy (host, addr_port, c - addr_port);
  host[c - addr_port] = '\0';
  strcpy (port, c + 1);

  memset (&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  s = getaddrinfo (host, port, &hints, &res);
  if (s != 0)
    {
      fprintf (stderr, "tcpsplice: %s: %s\n", addr_port, gai_strerror (s));
      return -1;
    }
  for (r = res; r; r = r->ai_next)
    {
      fd = socket (r->ai_family, r->ai_socktype, r->ai_protocol);
      if (fd < 0)
	continue;
      if (connect (fd, r->ai_addr, r->ai_addrlen) == 0)
	break;
      close (fd);
      fd = -1;
    }
  freeaddrinfo (res);
  return fd;
}

static int
listen_on (const char *addr_port)
{
  struct addrinfo hints, *res, *r;
  char host[256], port[16];
  const char *c;
  int fd = -1, s;

  c = strrchr (addr_port, ':');
  if (! c || c == addr_port
      || (size_t) (c - addr_port) >= sizeof host
      || strlen (c + 1) >= sizeof port)
    {
      fprintf (stderr, "tcpsplice: bad address `%s'\n", addr_port);
      return -1;
    }
  memcpy (host, addr_port, c - addr_port);
  host[c - addr_port] = '\0';
  strcpy (port, c + 1);

  memset (&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  s = getaddrinfo (host, port, &hints, &res);
  if (s != 0)
    {
      fprintf (stderr, "tcpsplice: %s: %s\n", addr_port, gai_strerror (s));
      return -1;
    }
    for (r = res; r; r = r->ai_next)
    {
      int one = 1;
      fd = socket (r->ai_family, r->ai_socktype, r->ai_protocol);
      if (fd < 0)
	continue;
      /* SO_REUSEADDR: a predecessor splice's accepted sockets may
	 sit in TIME_WAIT on this port after a rapid delete/add slot
	 reuse; without it the bind fails even though no listener
	 remains.  It does not allow stealing a live listener. */
      setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
      if (bind (fd, r->ai_addr, r->ai_addrlen) == 0
	  && listen (fd, 16) == 0)
	break;
      close (fd);
      fd = -1;
    }
  freeaddrinfo (res);
  if (fd < 0)
    fprintf (stderr, "tcpsplice: cannot listen on %s: %s\n", addr_port,
	     strerror (errno));
  return fd;
}

static int
write_all (int fd, const char *buf, size_t len)
{
  while (len > 0)
    {
      ssize_t n = write (fd, buf, len);
      if (n < 0)
	{
	  if (errno == EINTR)
	    continue;
	  return -1;
	}
      buf += n;
      len -= n;
    }
  return 0;
}

/* Splice RA/WA and RB/WB until both sides are done.  RA and WA differ
   only in stdio mode, where the peer socket is one direction and
   stdin/stdout the other.  EOF on one side is propagated as a
   write-side shutdown, not a close, so the peer sees a clean half-close
   like ssh expects.  */
static void
splice (int ra, int wa, int rb, int wb)
{
  int eof_a = 0, eof_b = 0;

  while (! (eof_a && eof_b))
    {
      struct pollfd pfd[2];
      char buf[16384];
      ssize_t n;
      int i;

      pfd[0].fd = ra;
      pfd[0].events = eof_a ? 0 : POLLIN;
      pfd[1].fd = rb;
      pfd[1].events = eof_b ? 0 : POLLIN;
      if (poll (pfd, 2, -1) < 0)
	{
	  if (errno == EINTR)
	    continue;
	  break;
	}
      for (i = 0; i < 2; i++)
	{
	  int from = i == 0 ? ra : rb, to = i == 0 ? wb : wa;
	  int *eof = i == 0 ? &eof_a : &eof_b;
	  if (! *eof && (pfd[i].revents & (POLLIN | POLLHUP)))
	    {
	      n = read (from, buf, sizeof buf);
	      if (n < 0 && errno == EINTR)
		continue;
	      if (n <= 0)
		{
		  *eof = 1;
		  shutdown (to, SHUT_WR);
		  continue;
		}
	      if (write_all (to, buf, n) != 0)
		*eof = 1;
	    }
	  if (pfd[i].revents & (POLLERR | POLLNVAL))
	    *eof = 1;
	}
    }
}

int
main (int argc, char **argv)
{
  int listen_mode = 0, lfd, cfd;

  signal (SIGPIPE, SIG_IGN);
  signal (SIGCHLD, SIG_IGN);

  if (argc >= 2 && (! strcmp (argv[1], "-h") || ! strcmp (argv[1], "--help")))
    {
      printf ("usage: tcpsplice -l IP:PORT IP:PORT\n"
	      "       tcpsplice IP:PORT\n"
	      "Pipe one TCP stream to another.  Listen mode accepts\n"
	      "per-connection and splices to IP:PORT (connecting per\n"
	      "client tolerates subhurd reboots).  Stdio mode splices\n"
	      "stdin/stdout to IP:PORT (the gatekeeper bridge).\n");
      return 0;
    }
  if (argc == 4 && ! strcmp (argv[1], "-l"))
    listen_mode = 1;
  else if (argc != 2)
    {
      fprintf (stderr,
	       "usage: tcpsplice -l IP:PORT IP:PORT\n"
	       "       tcpsplice IP:PORT\n");
      return 2;
    }

  if (listen_mode)
    {
      /* Bind retry: on rapid slot reuse the predecessor splice may
	 still be exiting (teardown TERMs it without waiting), so the
	 first bind can lose the race and the process would exit at
	 once, leaving a dead pidfile and a port nobody serves while
	 the dying predecessor still answers the caller's probe.
	 A few seconds of retries rides out the predecessor's exit;
	 a genuinely busy port still fails loudly after the window. */
      int tries;
      lfd = -1;
      for (tries = 0; tries < 20; tries++)
	{
	  lfd = listen_on (argv[2]);
	  if (lfd >= 0)
	    break;
	  usleep (250000);
	}
      if (lfd < 0)
	{
	  fprintf (stderr, "tcpsplice: listen on %s failed\n", argv[2]);
	  return 1;
	}
      for (;;)
	{
	  int sfd;
	  pid_t pid;
	  cfd = accept (lfd, 0, 0);
	  if (cfd < 0)
	    {
	      if (errno == EINTR)
		continue;
	      return 1;
	    }
	  pid = fork ();
	  if (pid < 0)
	    {
	      close (cfd);
	      continue;
	    }
	  if (pid == 0)
	    {
	      close (lfd);
	      sfd = connect_to (argv[3]);
	      if (sfd < 0)
		_exit (1);
	      splice (cfd, cfd, sfd, sfd);
	      _exit (0);
	    }
	  close (cfd);
	}
    }
  else
    {
      int sfd = connect_to (argv[1]);
      if (sfd < 0)
	return 1;
      splice (0, 1, sfd, sfd);
      return 0;
    }
}
