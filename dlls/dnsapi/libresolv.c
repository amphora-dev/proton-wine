/*
 * Unix interface for libresolv
 *
 * Copyright 2021 Hans Leidekker for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#if defined(HAVE_RESOLV) || defined(__ANDROID__)
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>

#ifdef HAVE_NETINET_IN_H
# include <netinet/in.h>
#endif
#ifdef HAVE_ARPA_NAMESER_H
# include <arpa/nameser.h>
#endif
#ifdef HAVE_RESOLV_H
# include <resolv.h>
#endif
#ifdef HAVE_NETDB_H
# include <netdb.h>
#endif
#ifdef __ANDROID__
# include <arpa/inet.h>
# include <ctype.h>
# include <errno.h>
# include <net/if.h>
# include <poll.h>
# include <stdint.h>
# include <sys/socket.h>
# include <time.h>
# include <unistd.h>
#endif

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "winbase.h"
#include "windns.h"
#define USE_WS_PREFIX
#include "ws2def.h"
#include "ws2ipdef.h"

#include "wine/debug.h"
#include "dnsapi.h"

WINE_DEFAULT_DEBUG_CHANNEL(dnsapi);

static inline int filter( unsigned short sin_family, USHORT family )
{
    if (sin_family != AF_INET && sin_family != AF_INET6) return TRUE;
    if (sin_family == AF_INET6 && family == WS_AF_INET) return TRUE;
    if (sin_family == AF_INET && family == WS_AF_INET6) return TRUE;

    return FALSE;
}

#ifdef HAVE_RESOLV

/* call res_init() just once because of a bug in Mac OS X 10.4 */
/* call once per thread on systems that have per-thread _res */
static void init_resolver( void )
{
    if (!(_res.options & RES_INIT)) res_init();
}

static unsigned long map_options( DWORD options )
{
    unsigned long ret = 0;

    if (options == DNS_QUERY_STANDARD)
        return RES_DEFAULT;

    if (options & DNS_QUERY_ACCEPT_TRUNCATED_RESPONSE)
        ret |= RES_IGNTC;
    if (options & DNS_QUERY_USE_TCP_ONLY)
        ret |= RES_USEVC;
    if (options & DNS_QUERY_NO_RECURSION)
        ret &= ~RES_RECURSE;
    if (options & DNS_QUERY_NO_LOCAL_NAME)
        ret &= ~RES_DNSRCH;
    if (options & DNS_QUERY_NO_HOSTS_FILE)
        ret |= RES_NOALIASES;
    if (options & DNS_QUERY_TREAT_AS_FQDN)
        ret &= ~RES_DEFNAMES;

    if (options & DNS_QUERY_DONT_RESET_TTL_VALUES)
        FIXME( "option DNS_QUERY_DONT_RESET_TTL_VALUES not implemented\n" );
    if (options & DNS_QUERY_RESERVED)
        FIXME( "option DNS_QUERY_RESERVED not implemented\n" );
    if (options & DNS_QUERY_WIRE_ONLY)
        FIXME( "option DNS_QUERY_WIRE_ONLY not implemented\n" );
    if (options & DNS_QUERY_NO_WIRE_QUERY)
        FIXME( "option DNS_QUERY_NO_WIRE_QUERY not implemented\n" );
    if (options & DNS_QUERY_BYPASS_CACHE)
        FIXME( "option DNS_QUERY_BYPASS_CACHE not implemented\n" );
    if (options & DNS_QUERY_RETURN_MESSAGE)
        FIXME( "option DNS_QUERY_RETURN_MESSAGE not implemented\n" );

    if (options & DNS_QUERY_NO_NETBT)
        TRACE( "netbios query disabled\n" );

    return ret;
}

static DNS_STATUS map_h_errno( int error )
{
    switch (error)
    {
    case NO_DATA:
    case HOST_NOT_FOUND: return DNS_ERROR_RCODE_NAME_ERROR;
    case TRY_AGAIN:      return DNS_ERROR_RCODE_SERVER_FAILURE;
    case NO_RECOVERY:    return DNS_ERROR_RCODE_REFUSED;
#ifdef NETDB_INTERNAL
    case NETDB_INTERNAL: return DNS_ERROR_RCODE;
#endif
    default:
        FIXME( "unmapped error code: %d\n", error );
        return DNS_ERROR_RCODE_NOT_IMPLEMENTED;
    }
}

static NTSTATUS resolv_get_searchlist( void *args )
{
    const struct get_searchlist_params *params = args;
    WCHAR *list = params->list;
    DWORD i, needed = 0;
    WCHAR *ptr, *end;

    init_resolver();

    for (i = 0; i < MAXDNSRCH + 1 && _res.dnsrch[i]; i++)
        needed += (strlen(_res.dnsrch[i]) + 1) * sizeof(WCHAR);
    needed += sizeof(WCHAR); /* null terminator */

    if (!list || *params->len < needed)
    {
        *params->len = needed;
        return !list ? ERROR_SUCCESS : ERROR_MORE_DATA;
    }

    *params->len = needed;

    ptr = list;
    end = ptr + needed / sizeof(WCHAR);
    for (i = 0; i < MAXDNSRCH + 1 && _res.dnsrch[i]; i++)
        ptr += ntdll_umbstowcs( _res.dnsrch[i], strlen(_res.dnsrch[i]) + 1, ptr, end - ptr );
    *ptr = 0; /* null terminator */
    return ERROR_SUCCESS;
}

#ifdef HAVE_RES_GETSERVERS

static NTSTATUS resolv_get_serverlist( void *args )
{
    const struct get_serverlist_params *params = args;
    DNS_ADDR_ARRAY *addrs = params->addrs;
    struct __res_state *state = &_res;
    DWORD i, found, total, needed;
    union res_sockaddr_union *buf;

    init_resolver();

    total = res_getservers( state, NULL, 0 );
    if (!total) return DNS_ERROR_NO_DNS_SERVERS;

    if (!addrs && params->family != WS_AF_INET && params->family != WS_AF_INET6)
    {
        *params->len = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[total]);
        return ERROR_SUCCESS;
    }

    buf = malloc( total * sizeof(union res_sockaddr_union) );
    if (!buf) return ERROR_NOT_ENOUGH_MEMORY;

    total = res_getservers( state, buf, total );

    for (i = 0, found = 0; i < total; i++)
    {
        if (filter( buf[i].sin.sin_family, params->family )) continue;
        found++;
    }
    if (!found)
    {
        free( buf );
        return DNS_ERROR_NO_DNS_SERVERS;
    }

    needed = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[found]);
    if (!addrs || *params->len < needed)
    {
        free( buf );
        *params->len = needed;
        return !addrs ? ERROR_SUCCESS : ERROR_MORE_DATA;
    }
    *params->len = needed;
    memset( addrs, 0, needed );
    addrs->AddrCount = addrs->MaxCount = found;

    for (i = 0, found = 0; i < total; i++)
    {
        if (filter( buf[i].sin.sin_family, params->family )) continue;

        if (buf[i].sin6.sin6_family == AF_INET6)
        {
            SOCKADDR_IN6 *sa = (SOCKADDR_IN6 *)addrs->AddrArray[found].MaxSa;
            sa->sin6_family = WS_AF_INET6;
            memcpy( &sa->sin6_addr, &buf[i].sin6.sin6_addr, sizeof(sa->sin6_addr) );
            addrs->AddrArray[found].Data.DnsAddrUserDword[0] = sizeof(*sa);
        }
        else
        {
            SOCKADDR_IN *sa = (SOCKADDR_IN *)addrs->AddrArray[found].MaxSa;
            sa->sin_family = WS_AF_INET;
            sa->sin_addr.WS_s_addr = buf[i].sin.sin_addr.s_addr;
            addrs->AddrArray[found].Data.DnsAddrUserDword[0] = sizeof(*sa);
        }
        found++;
    }

    free( buf );
    return ERROR_SUCCESS;
}

#else

static NTSTATUS resolv_get_serverlist( void *args )
{
    const struct get_serverlist_params *params = args;
    DNS_ADDR_ARRAY *addrs = params->addrs;
    DWORD needed, found, i;

    init_resolver();

    if (!_res.nscount) return DNS_ERROR_NO_DNS_SERVERS;
    if (!addrs && params->family != WS_AF_INET && params->family != WS_AF_INET6)
    {
        *params->len = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[_res.nscount]);
        return ERROR_SUCCESS;
    }

    for (i = 0, found = 0; i < _res.nscount; i++)
    {
        unsigned short sin_family = AF_INET;
#ifdef HAVE_STRUCT___RES_STATE__U__EXT_NSCOUNT6
        if (_res._u._ext.nsaddrs[i]) sin_family = _res._u._ext.nsaddrs[i]->sin6_family;
#endif
        if (filter( sin_family, params->family )) continue;
        found++;
    }
    if (!found) return DNS_ERROR_NO_DNS_SERVERS;

    needed = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[found]);
    if (!addrs || *params->len < needed)
    {
        *params->len = needed;
        return !addrs ? ERROR_SUCCESS : ERROR_MORE_DATA;
    }
    *params->len = needed;
    memset( addrs, 0, needed );
    addrs->AddrCount = addrs->MaxCount = found;

    for (i = 0, found = 0; i < _res.nscount; i++)
    {
        unsigned short sin_family = AF_INET;
#ifdef HAVE_STRUCT___RES_STATE__U__EXT_NSCOUNT6
        if (_res._u._ext.nsaddrs[i]) sin_family = _res._u._ext.nsaddrs[i]->sin6_family;
#endif
        if (filter( sin_family, params->family )) continue;

#ifdef HAVE_STRUCT___RES_STATE__U__EXT_NSCOUNT6
        if (sin_family == AF_INET6)
        {
            SOCKADDR_IN6 *sa = (SOCKADDR_IN6 *)addrs->AddrArray[found].MaxSa;
            sa->sin6_family = WS_AF_INET6;
            memcpy( &sa->sin6_addr, &_res._u._ext.nsaddrs[i]->sin6_addr, sizeof(sa->sin6_addr) );
            addrs->AddrArray[found].Data.DnsAddrUserDword[0] = sizeof(*sa);
        }
        else
#endif
        {
            SOCKADDR_IN *sa = (SOCKADDR_IN *)addrs->AddrArray[found].MaxSa;
            sa->sin_family = WS_AF_INET;
            sa->sin_addr.WS_s_addr = _res.nsaddr_list[i].sin_addr.s_addr;
            addrs->AddrArray[found].Data.DnsAddrUserDword[0] = sizeof(*sa);
        }
        found++;
    }

    return ERROR_SUCCESS;
}
#endif

static NTSTATUS resolv_set_serverlist( void *args )
{
    const IP4_ARRAY *addrs = args;
    int i;

    init_resolver();

    if (!addrs || !addrs->AddrCount) return ERROR_SUCCESS;
    if (addrs->AddrCount > MAXNS)
    {
        WARN( "too many servers: %d only using the first: %d\n",
              (UINT)addrs->AddrCount, MAXNS );
        _res.nscount = MAXNS;
    }
    else _res.nscount = addrs->AddrCount;

    for (i = 0; i < _res.nscount; i++)
        _res.nsaddr_list[i].sin_addr.s_addr = addrs->AddrArray[i];

    return ERROR_SUCCESS;
}

static NTSTATUS resolv_query( void *args )
{
    const struct query_params *params = args;
    DNS_STATUS ret = ERROR_SUCCESS;
    int len;

    init_resolver();
    _res.options |= map_options( params->options );

    if ((len = res_query( params->name, ns_c_in, params->type, params->buf, *params->len )) < 0)
        ret = map_h_errno( h_errno );
    else
        *params->len = len;
    return ret;
}

#elif defined(__ANDROID__)

#define ANDROID_MAX_NS      8
#define ANDROID_MAX_SEARCH  6
#define ANDROID_MAX_DOMAIN  256
#define ANDROID_UDP_TIMEOUT_MS 2000
#define ANDROID_TCP_TIMEOUT_MS 3000
#define ANDROID_UDP_RETRIES 2

struct android_resolv_conf
{
    struct sockaddr_storage servers[ANDROID_MAX_NS];
    DWORD server_count;
    char search[ANDROID_MAX_SEARCH][ANDROID_MAX_DOMAIN];
    DWORD search_count;
};

static _Thread_local struct sockaddr_storage tl_override_servers[ANDROID_MAX_NS];
static _Thread_local DWORD tl_override_count;

static void android_add_server_str( struct android_resolv_conf *conf, const char *str )
{
    struct sockaddr_storage ss;
    char ip[128];
    const char *pct;
    size_t len;

    if (conf->server_count >= ANDROID_MAX_NS || !str || !*str) return;
    pct = strchr( str, '%' );
    len = pct ? (size_t)(pct - str) : strlen( str );
    if (!len || len >= sizeof(ip)) return;
    memcpy( ip, str, len );
    ip[len] = '\0';

    memset( &ss, 0, sizeof(ss) );
    if (inet_pton( AF_INET, ip, &((struct sockaddr_in *)&ss)->sin_addr ) == 1)
    {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ss;
        sin->sin_family = AF_INET;
        sin->sin_port = htons( 53 );
        conf->servers[conf->server_count++] = ss;
    }
    else if (inet_pton( AF_INET6, ip, &((struct sockaddr_in6 *)&ss)->sin6_addr ) == 1)
    {
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&ss;
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons( 53 );
        if (pct && pct[1]) sin6->sin6_scope_id = if_nametoindex( pct + 1 );
        conf->servers[conf->server_count++] = ss;
    }
}

static void android_add_search_token( struct android_resolv_conf *conf, const char *tok )
{
    size_t len;

    if (conf->search_count >= ANDROID_MAX_SEARCH || !tok || !*tok) return;
    len = strlen( tok );
    while (len > 0 && tok[len - 1] == '.') len--;
    if (!len || len >= ANDROID_MAX_DOMAIN) return;
    memcpy( conf->search[conf->search_count], tok, len );
    conf->search[conf->search_count][len] = '\0';
    conf->search_count++;
}

static void android_load_resolv_conf( struct android_resolv_conf *conf )
{
    const char *path = getenv( "WINE_ANDROID_RESOLV_CONF" );
    const char *env_servers;
    FILE *fp;

    memset( conf, 0, sizeof(*conf) );
    if (path && *path && (fp = fopen( path, "r" )))
    {
        char line[512];
        while (fgets( line, sizeof(line), fp ))
        {
            char *p = line, *tok, *save = NULL;
            while (*p && isspace( (unsigned char)*p )) p++;
            if (!*p || *p == '#' || *p == ';') continue;
            tok = strtok_r( p, " \t\r\n", &save );
            if (!tok) continue;
            if (!strcmp( tok, "nameserver" ))
            {
                tok = strtok_r( NULL, " \t\r\n", &save );
                if (tok) android_add_server_str( conf, tok );
            }
            else if (!strcmp( tok, "search" ) || !strcmp( tok, "domain" ))
            {
                while ((tok = strtok_r( NULL, " \t\r\n", &save )))
                    android_add_search_token( conf, tok );
            }
        }
        fclose( fp );
    }

    if (!conf->server_count && (env_servers = getenv( "WINE_ANDROID_DNS_SERVERS" )) && *env_servers)
    {
        char copy[512], *tok, *save = NULL;
        size_t len = strlen( env_servers );
        if (len >= sizeof(copy)) len = sizeof(copy) - 1;
        memcpy( copy, env_servers, len );
        copy[len] = '\0';
        for (tok = strtok_r( copy, ", \t\r\n", &save ); tok; tok = strtok_r( NULL, ", \t\r\n", &save ))
            android_add_server_str( conf, tok );
    }
}

static int64_t android_monotonic_ms( void )
{
    struct timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int android_poll_fd( int fd, short events, int64_t deadline_ms )
{
    for (;;)
    {
        struct pollfd pfd = { fd, events, 0 };
        int64_t rem = deadline_ms - android_monotonic_ms();
        int ret;

        if (rem <= 0) return 0;
        ret = poll( &pfd, 1, rem > 60000 ? 60000 : (int)rem );
        if (ret < 0 && errno == EINTR) continue;
        return ret;
    }
}

static int android_encode_qname( const char *name, BYTE *out, size_t cap )
{
    const char *p = name;
    size_t pos = 0;

    if (!name || !*name) return -1;
    while (*p)
    {
        const char *dot = strchr( p, '.' );
        size_t label_len = dot ? (size_t)(dot - p) : strlen( p );

        if (label_len == 0)
        {
            /* Allow a single trailing dot only at the end of a non-empty name. */
            if (!dot && pos > 0) break;
            if (dot && dot[1] == '\0' && pos > 0) break;
            return -1;
        }
        if (label_len > 63 || pos + 1 + label_len + 1 > cap || pos + 1 + label_len + 1 > 255)
            return -1;

        out[pos++] = (BYTE)label_len;
        memcpy( out + pos, p, label_len );
        pos += label_len;

        if (!dot) break;
        p = dot + 1;
    }
    if (pos + 1 > cap) return -1;
    out[pos++] = 0;
    return (int)pos;
}

static int android_build_query( const char *name, WORD type, DWORD options, BYTE *buf, size_t cap, WORD *txid_out )
{
    WORD txid = (WORD)(arc4random() & 0xffff);
    int qname_len;
    size_t pos;

    if (cap < 12 + 5) return -1;
    memset( buf, 0, 12 );
    buf[0] = (BYTE)(txid >> 8);
    buf[1] = (BYTE)(txid & 0xff);
    buf[2] = (options & DNS_QUERY_NO_RECURSION) ? 0x00 : 0x01; /* RD */
    buf[5] = 1; /* QDCOUNT = 1 */

    qname_len = android_encode_qname( name, buf + 12, cap - 16 );
    if (qname_len < 0) return -1;
    pos = 12 + (size_t)qname_len;

    buf[pos++] = (BYTE)(type >> 8);
    buf[pos++] = (BYTE)(type & 0xff);
    buf[pos++] = 0x00;
    buf[pos++] = 0x01; /* QCLASS = IN */

    *txid_out = txid;
    return (int)pos;
}

static int android_query_udp( const struct sockaddr_storage *srv, const BYTE *req, size_t req_len,
                              WORD txid, BYTE *resp, size_t resp_cap, size_t *resp_len )
{
    socklen_t slen = (srv->ss_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    int fd, attempt;

    fd = socket( srv->ss_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP );
    if (fd < 0) return -1;
    if (connect( fd, (const struct sockaddr *)srv, slen ) < 0)
    {
        close( fd );
        return -1;
    }

    for (attempt = 0; attempt < ANDROID_UDP_RETRIES; attempt++)
    {
        int64_t deadline = android_monotonic_ms() + ANDROID_UDP_TIMEOUT_MS;
        ssize_t sent;

        do {
            sent = send( fd, req, req_len, MSG_NOSIGNAL );
        } while (sent < 0 && errno == EINTR);
        if (sent != (ssize_t)req_len) break;

        for (;;)
        {
            int pr = android_poll_fd( fd, POLLIN, deadline );
            ssize_t n;

            if (pr <= 0) break;
            n = recv( fd, resp, resp_cap, MSG_DONTWAIT );
            if (n < 0)
            {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                close( fd );
                return -1;
            }
            if (n < 12) continue;
            if (((WORD)resp[0] << 8 | resp[1]) != txid) continue;
            if (!(resp[2] & 0x80)) continue; /* QR must be 1 (response) */
            *resp_len = (size_t)n;
            close( fd );
            return 0;
        }
    }

    close( fd );
    return -1;
}

static int android_send_all( int fd, const BYTE *buf, size_t len, int64_t deadline )
{
    size_t off = 0;
    while (off < len)
    {
        ssize_t n = send( fd, buf + off, len - off, MSG_NOSIGNAL );
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            if (android_poll_fd( fd, POLLOUT, deadline ) <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static int android_recv_all( int fd, BYTE *buf, size_t len, int64_t deadline )
{
    size_t off = 0;
    while (off < len)
    {
        ssize_t n = recv( fd, buf + off, len - off, 0 );
        if (n > 0) { off += (size_t)n; continue; }
        if (n == 0) return -1;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            if (android_poll_fd( fd, POLLIN, deadline ) <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static int android_query_tcp( const struct sockaddr_storage *srv, const BYTE *req, size_t req_len,
                              WORD txid, BYTE *resp, size_t resp_cap, size_t *resp_len )
{
    socklen_t slen = (srv->ss_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    int fd, err = 0;
    int64_t deadline;
    socklen_t errlen = sizeof(err);
    BYTE prefix[2];
    size_t msg_len;

    fd = socket( srv->ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP );
    if (fd < 0) return -1;
    deadline = android_monotonic_ms() + ANDROID_TCP_TIMEOUT_MS;

    if (connect( fd, (const struct sockaddr *)srv, slen ) < 0)
    {
        if (errno != EINPROGRESS || android_poll_fd( fd, POLLOUT, deadline ) <= 0 ||
            getsockopt( fd, SOL_SOCKET, SO_ERROR, &err, &errlen ) < 0 || err != 0)
        {
            close( fd );
            return -1;
        }
    }

    prefix[0] = (BYTE)(req_len >> 8);
    prefix[1] = (BYTE)(req_len & 0xff);
    if (android_send_all( fd, prefix, 2, deadline ) < 0 ||
        android_send_all( fd, req, req_len, deadline ) < 0 ||
        android_recv_all( fd, prefix, 2, deadline ) < 0)
    {
        close( fd );
        return -1;
    }

    msg_len = ((size_t)prefix[0] << 8) | prefix[1];
    if (msg_len < 12 || msg_len > resp_cap)
    {
        close( fd );
        return -1;
    }
    if (android_recv_all( fd, resp, msg_len, deadline ) < 0)
    {
        close( fd );
        return -1;
    }
    close( fd );

    if (((WORD)resp[0] << 8 | resp[1]) != txid || !(resp[2] & 0x80)) return -1;
    *resp_len = msg_len;
    return 0;
}

static DNS_STATUS android_query_one_name( const struct sockaddr_storage *servers, DWORD server_count,
                                          const char *name, WORD type, DWORD options,
                                          BYTE *out_buf, DWORD *out_len )
{
    BYTE req[512];
    WORD txid;
    int req_len;
    DWORD i;
    DNS_STATUS last_err = DNS_ERROR_RCODE_SERVER_FAILURE;

    if (!out_buf || !out_len || *out_len < 12) return ERROR_MORE_DATA;
    req_len = android_build_query( name, type, options, req, sizeof(req), &txid );
    if (req_len < 0) return ERROR_INVALID_NAME;

    for (i = 0; i < server_count; i++)
    {
        size_t resp_len = 0;
        int ok = -1;

        if (!(options & DNS_QUERY_USE_TCP_ONLY))
        {
            ok = android_query_udp( &servers[i], req, (size_t)req_len, txid, out_buf, *out_len, &resp_len );
            if (ok == 0 && (out_buf[2] & 0x02) && !(options & DNS_QUERY_ACCEPT_TRUNCATED_RESPONSE))
                ok = android_query_tcp( &servers[i], req, (size_t)req_len, txid, out_buf, *out_len, &resp_len );
        }
        else
        {
            ok = android_query_tcp( &servers[i], req, (size_t)req_len, txid, out_buf, *out_len, &resp_len );
        }

        if (ok != 0) continue;

        {
            BYTE rcode = out_buf[3] & 0x0f;
            WORD ancount = ((WORD)out_buf[6] << 8) | out_buf[7];

            switch (rcode)
            {
            case 0: /* NOERROR */
                if (ancount > 0)
                {
                    *out_len = (DWORD)resp_len;
                    return ERROR_SUCCESS;
                }
                return DNS_ERROR_RCODE_NAME_ERROR;
            case 1: return DNS_ERROR_RCODE_FORMAT_ERROR;
            case 2: last_err = DNS_ERROR_RCODE_SERVER_FAILURE; break;
            case 3: return DNS_ERROR_RCODE_NAME_ERROR;
            case 4: return DNS_ERROR_RCODE_NOT_IMPLEMENTED;
            case 5: last_err = DNS_ERROR_RCODE_REFUSED; break;
            default: last_err = DNS_ERROR_RCODE_SERVER_FAILURE; break;
            }
        }
    }

    return last_err;
}

static NTSTATUS resolv_get_searchlist( void *args )
{
    const struct get_searchlist_params *params = args;
    struct android_resolv_conf conf;
    WCHAR *list = params->list;
    DWORD i, needed = 0;
    WCHAR *ptr, *end;

    android_load_resolv_conf( &conf );
    for (i = 0; i < conf.search_count; i++)
        needed += (strlen( conf.search[i] ) + 1) * sizeof(WCHAR);
    needed += sizeof(WCHAR);

    if (!list || *params->len < needed)
    {
        *params->len = needed;
        return !list ? ERROR_SUCCESS : ERROR_MORE_DATA;
    }

    *params->len = needed;
    ptr = list;
    end = ptr + needed / sizeof(WCHAR);
    for (i = 0; i < conf.search_count; i++)
        ptr += ntdll_umbstowcs( conf.search[i], strlen( conf.search[i] ) + 1, ptr, end - ptr );
    *ptr = 0;
    return ERROR_SUCCESS;
}

static NTSTATUS resolv_get_serverlist( void *args )
{
    const struct get_serverlist_params *params = args;
    struct android_resolv_conf conf;
    DNS_ADDR_ARRAY *addrs = params->addrs;
    DWORD i, found = 0, needed;

    android_load_resolv_conf( &conf );
    if (!conf.server_count) return DNS_ERROR_NO_DNS_SERVERS;

    if (!addrs && params->family != WS_AF_INET && params->family != WS_AF_INET6)
    {
        *params->len = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[conf.server_count]);
        return ERROR_SUCCESS;
    }

    for (i = 0; i < conf.server_count; i++)
    {
        if (filter( conf.servers[i].ss_family, params->family )) continue;
        found++;
    }
    if (!found) return DNS_ERROR_NO_DNS_SERVERS;

    needed = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[found]);
    if (!addrs || *params->len < needed)
    {
        *params->len = needed;
        return !addrs ? ERROR_SUCCESS : ERROR_MORE_DATA;
    }

    *params->len = needed;
    memset( addrs, 0, needed );
    addrs->AddrCount = addrs->MaxCount = found;

    for (i = 0, found = 0; i < conf.server_count; i++)
    {
        if (filter( conf.servers[i].ss_family, params->family )) continue;

        if (conf.servers[i].ss_family == AF_INET6)
        {
            const struct sockaddr_in6 *src = (const struct sockaddr_in6 *)&conf.servers[i];
            SOCKADDR_IN6 *sa = (SOCKADDR_IN6 *)addrs->AddrArray[found].MaxSa;
            sa->sin6_family = WS_AF_INET6;
            memcpy( &sa->sin6_addr, &src->sin6_addr, sizeof(sa->sin6_addr) );
            addrs->AddrArray[found].Data.DnsAddrUserDword[0] = sizeof(*sa);
        }
        else
        {
            const struct sockaddr_in *src = (const struct sockaddr_in *)&conf.servers[i];
            SOCKADDR_IN *sa = (SOCKADDR_IN *)addrs->AddrArray[found].MaxSa;
            sa->sin_family = WS_AF_INET;
            sa->sin_addr.WS_s_addr = src->sin_addr.s_addr;
            addrs->AddrArray[found].Data.DnsAddrUserDword[0] = sizeof(*sa);
        }
        found++;
    }

    return ERROR_SUCCESS;
}

static NTSTATUS resolv_set_serverlist( void *args )
{
    const IP4_ARRAY *addrs = args;
    DWORD i;

    tl_override_count = 0;
    if (!addrs || !addrs->AddrCount) return ERROR_SUCCESS;

    tl_override_count = addrs->AddrCount > ANDROID_MAX_NS ? ANDROID_MAX_NS : addrs->AddrCount;
    for (i = 0; i < tl_override_count; i++)
    {
        struct sockaddr_in *sin = (struct sockaddr_in *)&tl_override_servers[i];
        memset( &tl_override_servers[i], 0, sizeof(tl_override_servers[i]) );
        sin->sin_family = AF_INET;
        sin->sin_port = htons( 53 );
        sin->sin_addr.s_addr = addrs->AddrArray[i];
    }
    return ERROR_SUCCESS;
}

static NTSTATUS resolv_query( void *args )
{
    const struct query_params *params = args;
    struct android_resolv_conf conf;
    const struct sockaddr_storage *servers;
    DWORD server_count;
    DNS_STATUS ret;

    android_load_resolv_conf( &conf );
    if (tl_override_count > 0)
    {
        servers = tl_override_servers;
        server_count = tl_override_count;
    }
    else
    {
        servers = conf.servers;
        server_count = conf.server_count;
    }
    if (!server_count) return DNS_ERROR_NO_DNS_SERVERS;

    if (!strchr( params->name, '.' ) &&
        !(params->options & (DNS_QUERY_NO_LOCAL_NAME | DNS_QUERY_TREAT_AS_FQDN)) &&
        conf.search_count > 0)
    {
        DWORD i;
        for (i = 0; i < conf.search_count; i++)
        {
            char fqdn[512];
            DWORD cap = *params->len;
            int n = snprintf( fqdn, sizeof(fqdn), "%s.%s", params->name, conf.search[i] );
            if (n <= 0 || (size_t)n >= sizeof(fqdn)) continue;
            ret = android_query_one_name( servers, server_count, fqdn, params->type,
                                          params->options, params->buf, &cap );
            if (ret == ERROR_SUCCESS)
            {
                *params->len = cap;
                return ERROR_SUCCESS;
            }
        }
    }

    return android_query_one_name( servers, server_count, params->name, params->type,
                                   params->options, params->buf, params->len );
}

#endif /* HAVE_RESOLV / __ANDROID__ */

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    resolv_get_searchlist,
    resolv_get_serverlist,
    resolv_set_serverlist,
    resolv_query,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

typedef ULONG PTR32;

static NTSTATUS wow64_resolv_get_searchlist( void *args )
{
    struct
    {
        PTR32  list;
        PTR32  len;
    } const *params32 = args;

    struct get_searchlist_params params =
    {
        ULongToPtr(params32->list),
        ULongToPtr(params32->len)
    };

    return resolv_get_searchlist( &params );
}

static NTSTATUS wow64_resolv_get_serverlist( void *args )
{
    struct
    {
        USHORT family;
        PTR32  addrs;
        PTR32  len;
    } const *params32 = args;

    struct get_serverlist_params params =
    {
        params32->family,
        ULongToPtr(params32->addrs),
        ULongToPtr(params32->len)
    };

    return resolv_get_serverlist( &params );
}

static NTSTATUS wow64_resolv_query( void *args )
{
    struct
    {
        PTR32  name;
        WORD   type;
        DWORD  options;
        PTR32  buf;
        PTR32  len;
    } const *params32 = args;

    struct query_params params =
    {
        ULongToPtr(params32->name),
        params32->type,
        params32->options,
        ULongToPtr(params32->buf),
        ULongToPtr(params32->len)
    };

    return resolv_query( &params );
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    wow64_resolv_get_searchlist,
    wow64_resolv_get_serverlist,
    resolv_set_serverlist,
    wow64_resolv_query,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif  /* _WIN64 */

#endif /* HAVE_RESOLV || __ANDROID__ */
