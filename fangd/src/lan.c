/* The camera's place in the local network, and sockets for finding devices in it. */
#include "conn.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define INTERFACE "wlan0"

struct lan lan;

static int get_setting(int fd, unsigned long request, struct ifreq *r) {
  memset(r, 0, sizeof *r);
  strcpy(r->ifr_name, INTERFACE);
  return ioctl(fd, request, r) == 0;
}

static struct in_addr get_address(int fd, unsigned long request) { /* 0 if there is none */
  struct ifreq r;
  if (!get_setting(fd, request, &r))
    return (struct in_addr){ 0 };
  return ((struct sockaddr_in *)&r.ifr_addr)->sin_addr;
}

void lan_update(void) { /* DHCP may take a while, or give another address later */
  static int fd = -1;
  if (fd < 0)
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  struct in_addr now = get_address(fd, SIOCGIFADDR);
  if (now.s_addr == lan.address.s_addr)
    return;
  lan.address = now;
  lan.netmask = get_address(fd, SIOCGIFNETMASK);
  struct ifreq r;
  if (get_setting(fd, SIOCGIFHWADDR, &r))
    memcpy(lan.mac, r.ifr_hwaddr.sa_data, sizeof lan.mac);
}

/* Whether a packet comes from another device in the same network. Nobody outside may ask us to
   answer, or use us to flood others with answers. */
int lan_is_neighbor(struct in_addr from) {
  if (!lan.address.s_addr || from.s_addr == lan.address.s_addr)
    return 0;
  return !((from.s_addr ^ lan.address.s_addr) & lan.netmask.s_addr);
}

/* A UDP socket for a protocol that talks to a group. hops: how far its packets go. Returns -1 on
   failure. */
int lan_open(int port, int hops) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0), on = 1, off = 0;
  if (fd < 0)
    return -1;
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  fcntl(fd, F_SETFL, O_NONBLOCK);
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &off, sizeof off);
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof hops);
  setsockopt(fd, IPPROTO_IP, IP_TTL, &hops, sizeof hops);
  struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(port) };
  if (bind(fd, (struct sockaddr *)&any, sizeof any) == 0)
    return fd;
  int reason = errno;
  close(fd);
  errno = reason;
  return -1;
}

void lan_join(int fd, const char *group) { /* again after each change of address */
  struct ip_mreqn m = { .imr_ifindex = if_nametoindex(INTERFACE) };
  m.imr_multiaddr.s_addr = inet_addr(group);
  setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &m, sizeof m);
  if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) ||
      setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof m))
    log_msg("lan: cannot join %s: %s", group, strerror(errno));
}

/* Switches and access points may pass a group's packets on only to devices that said they want
   them. That is the kernel's job (IGMP), but this camera's kernel was built without it. So we say
   it ourselves, every minute. Groups that begin with 224.0.0 do not need it. */
void lan_report_membership(const char *group) {
  int fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_IGMP);
  if (fd < 0)
    return;
  static const u8 router_alert[4] = { 0x94, 4, 0, 0 };
  struct ip_mreqn m = { .imr_ifindex = if_nametoindex(INTERFACE) };
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof m);
  setsockopt(fd, IPPROTO_IP, IP_OPTIONS, router_alert, sizeof router_alert);

  struct sockaddr_in to = { .sin_family = AF_INET };
  to.sin_addr.s_addr = inet_addr(group);
  u8 report[8] = { 0x16 }; /* "I am a member", IGMP version 2 */
  memcpy(report + 4, &to.sin_addr, 4);
  u32 sum = 0;
  for (int i = 0; i < 8; i += 2)
    sum += report[i] << 8 | report[i + 1];
  sum = ~((sum & 0xffff) + (sum >> 16));
  report[2] = sum >> 8;
  report[3] = sum;
  if (sendto(fd, report, sizeof report, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to) < 0) {
    /* the next one is due in a minute */
  }
  close(fd);
}
