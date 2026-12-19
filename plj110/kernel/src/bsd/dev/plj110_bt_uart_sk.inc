/* SPDX-License-Identifier: APSL-2.0
 * Portions Copyright (c) 1999-2003 Apple Computer, Inc. All Rights Reserved.
 * Copyright (c) 2026 daimile2 and contributors.
 * PLJ110 changes 2026-12-15: adapted QcaBluetooth 986d631 src/qbt_transport.c
 * provider allocation, control ABI and slot I/O for the MT6653 serial FIFO.
 * No Qualcomm hardware or userland code. See plj110/bluetooth/APSL-2.0.txt.
 * Upstream notice:
 * SPDX-FileCopyrightText: 2026 daimile2 and contributors
 * SPDX-License-Identifier: APSL-2.0
 *
 * Copyright (c) 2026 daimile2 and contributors. All Rights Reserved.
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. Please obtain a copy of the License at
 * https://opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * Publication/notice: 2026-11-05. Interface adaptation provenance is recorded
 * in NOTICE.md. This companion notice preserves the byte-identical audited
 * source and does not relicense upstream XNU code or grant Apple binary rights.
 */
#include <sys/codesign.h>
#include <sys/kauth.h>
#include <sys/kern_control.h>
#include <sys/mbuf.h>
#include <sys/mcache.h>
#include <uuid/uuid.h>
#include <skywalk/os_skywalk.h>
#include <kern/task.h>

/* One control owner, one kernel pipe, one serial session. All fields except
 * the registration handle are protected by serial_lock. No second byte queue:
 * only the existing worker can claim, translate, drain and finish frames. */
static kern_ctl_ref plj110_sk_ctl;
static int plj110_sk_registered;
static struct {
    bool connected, creating, closing, ready;
    uint32_t unit, spec[3], busy;
    pid_t pid;
    nexus_controller_t ncd;
    kern_pbufpool_t pool;
    uuid_t provider, instance;
    kern_nexus_t nexus;
    kern_channel_ring_t rxring, txring;
} sk;

static bool sk_peer(proc_t p)
{
    if(!p || kauth_getuid()!=501 || !csproc_get_platform_binary(p)) return false;
    const char *id=csproc_get_identity(p);
    return id && !strcmp(id,"com.apple.bluetoothd");
}

static void plj110_sk_notify(bool tx)
{
    lck_mtx_lock(&serial_lock);
    kern_channel_ring_t ring=tx?sk.txring:sk.rxring;
    if(sk.ready && !sk.closing && ring) {
        ++sk.busy;
        lck_mtx_unlock(&serial_lock);
        (void)kern_channel_notify(ring,0);
        lck_mtx_lock(&serial_lock);
        if(!--sk.busy) wakeup(&sk.busy);
    }
    lck_mtx_unlock(&serial_lock);
}

static void sk_drain_locked(void)
{
    while(sk.busy) (void)msleep(&sk.busy,&serial_lock,PZERO,"plj110skdrain",NULL);
}

static errno_t bt_sk_pre_connect(kern_nexus_provider_t prov __unused,proc_t p,kern_nexus_t nx,
    nexus_port_t port,kern_channel_t channel __unused,void **ctx __unused)
{
    if(!sk_peer(p) || port!=NEXUS_PORT_KERNEL_PIPE_CLIENT) return EPERM;
    lck_mtx_lock(&serial_lock);
    int error=io_status();
    if(!error && (!sk.connected || sk.closing || !sk.ncd || sk.pid!=proc_pid(p) || sk.nexus))
        error=ENOTCONN;
    if(!error) sk.nexus=nx;
    lck_mtx_unlock(&serial_lock);
    return error;
}

static errno_t bt_sk_connected(kern_nexus_provider_t prov __unused,kern_nexus_t nx,
    kern_channel_t channel __unused)
{
    lck_mtx_lock(&serial_lock);
    bool valid=sk.nexus==nx && !sk.closing && sk.txring && sk.rxring && !io_status();
    if(valid) sk.ready=true;
    lck_mtx_unlock(&serial_lock);
    printf("PLJ110 BT: UART.SK channel ready=%d\n",valid);
    return valid?0:ENXIO;
}

/* Invalidate queued but not yet claimed frames as soon as either half
 * closes. Keep serial.opened until both rings and provider are retired;
 * an in-flight UART claim still blocks the next open until physical drain. */
static void sk_quiesce_locked(void)
{
    if(!sk.closing) {
        sk.closing=true;
        sk.ready=false;
        serial.read_stopping=true;
        serial.generation++;
        serial.rhead=serial.rlen=serial.thead=serial.tlen=0;
        wake_io();
    }
}

static void bt_sk_pre_disconnect(kern_nexus_provider_t prov __unused,kern_nexus_t nx,
    kern_channel_t channel __unused)
{
    lck_mtx_lock(&serial_lock);
    if(sk.nexus==nx) {
        sk_quiesce_locked();
        sk_drain_locked();
    }
    lck_mtx_unlock(&serial_lock);
}
static void bt_sk_disconnected(kern_nexus_provider_t prov __unused,kern_nexus_t nx __unused,
    kern_channel_t channel __unused) {}

static errno_t bt_sk_ring_init(kern_nexus_provider_t prov __unused,kern_nexus_t nx,
    kern_channel_t channel __unused,kern_channel_ring_t ring,boolean_t tx,void **ctx __unused)
{
    lck_mtx_lock(&serial_lock);
    kern_channel_ring_t *dest=tx?&sk.txring:&sk.rxring;
    bool valid=sk.nexus==nx && !sk.closing && !*dest;
    if(valid) *dest=ring;
    lck_mtx_unlock(&serial_lock);
    return valid?0:ENXIO;
}

static void bt_sk_ring_fini(kern_nexus_provider_t prov __unused,kern_nexus_t nx,kern_channel_ring_t ring)
{
    lck_mtx_lock(&serial_lock);
    if(sk.nexus==nx && (ring==sk.txring || ring==sk.rxring)) {
        sk.ready=false;
        sk_drain_locked();
        if(ring==sk.txring) sk.txring=NULL;
        if(ring==sk.rxring) sk.rxring=NULL;
    }
    lck_mtx_unlock(&serial_lock);
}

static errno_t sk_status_locked(kern_nexus_t nx,kern_channel_ring_t ring,bool tx)
{
    if(!sk.ready || sk.closing || sk.nexus!=nx || (tx?sk.txring:sk.rxring)!=ring)
        return ENOTCONN;
    return io_status();
}

static errno_t bt_sk_sync_tx(kern_nexus_provider_t prov __unused,kern_nexus_t nx,
    kern_channel_ring_t ring,uint32_t flags __unused)
{
    kern_channel_slot_t prev=NULL,slot;
    lck_mtx_lock(&serial_lock);
    int error=sk_status_locked(nx,ring,true);
    if(error) { lck_mtx_unlock(&serial_lock); return error; }
    for(slot=kern_channel_get_next_slot(ring,NULL,NULL);slot;slot=kern_channel_get_next_slot(ring,slot,NULL)) {
        kern_packet_t ph=kern_channel_slot_get_packet(ring,slot);
        if(!ph) { error=EPROTO; break; }
        kern_buflet_t buf=kern_packet_get_next_buflet(ph,NULL);
        uint32_t n=kern_packet_get_data_length(ph);
        if(!buf || !kern_buflet_get_data_address(buf) || n>sk.spec[0] ||
           kern_buflet_get_data_offset(buf)>kern_buflet_get_data_limit(buf) ||
           n>kern_buflet_get_data_limit(buf)-kern_buflet_get_data_offset(buf)) {
            error=EPROTO; break;
        }
        if(n>BT_SERIAL_FIFO-serial.tlen) break;
        const uint8_t *data=(const uint8_t *)kern_buflet_get_data_address(buf)+kern_buflet_get_data_offset(buf);
        put(serial.tx,serial.thead,&serial.tlen,data,n);
        prev=slot;
    }
    if(prev) { kern_channel_advance_slot(ring,prev); (void)kern_channel_reclaim(ring); wake_io(); }
    lck_mtx_unlock(&serial_lock);
    return error;
}

static errno_t bt_sk_sync_rx(kern_nexus_provider_t prov __unused,kern_nexus_t nx,
    kern_channel_ring_t ring,uint32_t flags __unused)
{
    kern_channel_slot_t prev=NULL,slot;
    kern_pbufpool_t pool=NULL;
    if(kern_nexus_get_pbufpool(nx,NULL,&pool) || !pool) return ENXIO;
    lck_mtx_lock(&serial_lock);
    int error=sk_status_locked(nx,ring,false);
    if(error) { lck_mtx_unlock(&serial_lock); return error; }
    (void)kern_channel_reclaim(ring);
    uint32_t start=serial.rlen;
    for(slot=kern_channel_get_next_slot(ring,NULL,NULL);slot && serial.rlen;slot=kern_channel_get_next_slot(ring,slot,NULL)) {
        kern_packet_t ph=0;
        if(kern_pbufpool_alloc_nosleep(pool,1,&ph)) break;
        kern_buflet_t buf=kern_packet_get_next_buflet(ph,NULL);
        uint32_t n=MIN(serial.rlen,sk.spec[0]);
        if(!buf || !kern_buflet_get_data_address(buf) || n>kern_buflet_get_data_limit(buf)) {
            kern_pbufpool_free(pool,ph); error=EPROTO; break;
        }
        peek(kern_buflet_get_data_address(buf),serial.rx,serial.rhead,n);
        kern_packet_clear_flow_uuid(ph);
        if(kern_buflet_set_data_offset(buf,0) || kern_buflet_set_data_length(buf,n) ||
           kern_packet_finalize(ph) || kern_channel_slot_attach_packet(ring,slot,ph)) {
            kern_pbufpool_free(pool,ph); error=EIO; break;
        }
        serial.rhead=(serial.rhead+n)%BT_SERIAL_FIFO;
        serial.rlen-=n;
        prev=slot;
    }
    if(prev) {
        kern_channel_advance_slot(ring,prev);
        if(!serial.logged_rx) {
            serial.logged_rx=true;
            printf("PLJ110 BT: UART.SK first RX published generation=%u bytes=%u\n",serial.generation,start-serial.rlen);
        }
        wake_io();
    }
    lck_mtx_unlock(&serial_lock);
    return error;
}

static void bt_sk_destroy(nexus_controller_t ncd,const uuid_t provider,const uuid_t instance,kern_pbufpool_t pool)
{
    if(!uuid_is_null(instance)) (void)kern_nexus_controller_free_provider_instance(ncd,instance);
    if(pool) kern_pbufpool_destroy(pool);
    if(!uuid_is_null(provider)) (void)kern_nexus_controller_deregister_provider(ncd,provider);
    if(ncd) kern_nexus_controller_destroy(ncd);
}
static errno_t bt_sk_create(const uint32_t spec[3],pid_t pid,nexus_controller_t *ncdp,uuid_t provider,uuid_t instance,kern_pbufpool_t *poolp)
{
    nexus_controller_t ncd=NULL;nexus_attr_t attr=NULL;kern_pbufpool_t pool=NULL;uuid_t domain;
    uuid_clear(provider);uuid_clear(instance);
    errno_t e=kern_nexus_controller_create(&ncd);
    if(!e) e=kern_nexus_get_default_domain_provider(NEXUS_TYPE_KERNEL_PIPE,&domain);
    if(!e) e=kern_nexus_attr_create(&attr);
    if(!e) e=kern_nexus_attr_set(attr,NEXUS_ATTR_SLOT_BUF_SIZE,spec[0]);
    if(!e) e=kern_nexus_attr_set(attr,NEXUS_ATTR_TX_SLOTS,spec[1]);
    if(!e) e=kern_nexus_attr_set(attr,NEXUS_ATTR_RX_SLOTS,spec[2]);
    if(!e) {
        struct kern_nexus_provider_init init={
            .nxpi_version=KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION,.nxpi_flags=NXPIF_VIRTUAL_DEVICE,
            .nxpi_pre_connect=bt_sk_pre_connect,.nxpi_connected=bt_sk_connected,
            .nxpi_pre_disconnect=bt_sk_pre_disconnect,.nxpi_disconnected=bt_sk_disconnected,
            .nxpi_ring_init=bt_sk_ring_init,.nxpi_ring_fini=bt_sk_ring_fini,
            .nxpi_sync_tx=bt_sk_sync_tx,.nxpi_sync_rx=bt_sk_sync_rx,
        };
        e=kern_nexus_controller_register_provider(ncd,domain,(const uint8_t *)"com.apple.uart.sk.bluetooth",&init,sizeof(init),attr,(uuid_t *)provider);
    }
    if(attr) kern_nexus_attr_destroy(attr);
    if(!e) {
        struct kern_pbufpool_init pp={.kbi_version=KERN_PBUFPOOL_CURRENT_VERSION,.kbi_flags=KBIF_VIRTUAL_DEVICE|KBIF_QUANTUM,
            .kbi_packets=(spec[1]+spec[2])*2,.kbi_bufsize=spec[0],.kbi_max_frags=1};
        (void)snprintf((char *)pp.kbi_name,sizeof(pp.kbi_name),"com.apple.kpipe.uart.bluetooth");
        e=kern_pbufpool_create(&pp,&pool,NULL);
    }
    if(!e) {
        struct kern_nexus_init init={.nxi_version=KERN_NEXUS_CURRENT_VERSION,.nxi_tx_pbufpool=pool};
        e=kern_nexus_controller_alloc_provider_instance(ncd,provider,NULL,NULL,(uuid_t *)instance,&init);
    }
    if(!e) {
        nexus_port_t port=NEXUS_PORT_KERNEL_PIPE_CLIENT;
        e=kern_nexus_controller_bind_provider_instance(ncd,instance,&port,pid,NULL,NULL,0,NEXUS_BIND_PID);
    }
    if(e) {bt_sk_destroy(ncd,provider,instance,pool);return e;}
    *ncdp=ncd;*poolp=pool;
    return 0;
}

static errno_t sk_connect(kern_ctl_ref ref __unused,struct sockaddr_ctl *sac,void **info)
{
    proc_t p=current_proc();
    if(!sk_peer(p)) return EPERM;
    /* Reuse admission, RX watermark and FIFO generation. If the legacy tty
     * owns the session, or an earlier drain is outstanding, this must fail. */
    int error=serial_open(0,0,0,p);
    if(error) return error;
    lck_mtx_lock(&serial_lock);
    sk.connected=true;
    sk.pid=proc_pid(p);
    sk.unit=sac->sc_unit;
    *info=&sk;
    lck_mtx_unlock(&serial_lock);
    printf("PLJ110 BT: UART.SK control connected unit=%u pid=%d\n",sac->sc_unit,proc_pid(p));
    return 0;
}

static errno_t sk_disconnect(kern_ctl_ref ref __unused,u_int32_t unit,void *info)
{
    lck_mtx_lock(&serial_lock);
    if(info!=&sk || !sk.connected || sk.unit!=unit) {
        lck_mtx_unlock(&serial_lock);
        return ENOTCONN;
    }
    sk.connected=false;
    sk_quiesce_locked();
    while(sk.creating) (void)msleep(&sk.creating,&serial_lock,PZERO,"plj110skclose",NULL);
    sk_drain_locked();
    /* A late channel callback must not claim a new session's rings. */
    nexus_controller_t ncd=sk.ncd;
    kern_pbufpool_t pool=sk.pool;
    uuid_t provider,instance;
    uuid_copy(provider,sk.provider);
    uuid_copy(instance,sk.instance);
    sk.nexus=NULL;
    lck_mtx_unlock(&serial_lock);
    if(ncd) bt_sk_destroy(ncd,provider,instance,pool);
    lck_mtx_lock(&serial_lock);
    memset(&sk,0,sizeof(sk));
    lck_mtx_unlock(&serial_lock);
    return serial_close(0,0,0,current_proc());
}

static errno_t sk_send(kern_ctl_ref ref __unused,u_int32_t unit __unused,
    void *info __unused,mbuf_t m,int flags __unused)
{
    mbuf_freem(m);
    return EOPNOTSUPP;
}

static int sk_owner_locked(uint32_t unit,const void *info)
{
    if(info!=&sk || !sk.connected || sk.closing || unit!=sk.unit) return ENOTCONN;
    if(sk.pid!=proc_pid(current_proc())) return EPERM;
    return io_status();
}

static errno_t sk_setopt(kern_ctl_ref ref __unused,u_int32_t unit,void *info,int opt,void *data,size_t len)
{
    if(!data) return EINVAL;
    lck_mtx_lock(&serial_lock);
    int error=sk_owner_locked(unit,info);
    if(error) goto out;
    if((uint32_t)opt==0x80487414u) { /* TIOCSETA: validate the worker-owned line. */
        struct bt_termios64 line;
        if(len!=sizeof(line)) { error=EINVAL; goto out; }
        memcpy(&line,data,sizeof(line));
        if((line.cflag&(0x300|0x400|0x1000|0x30000))!=0x30300 ||
           line.ispeed!=serial.baud || line.ospeed!=serial.baud) error=EINVAL;
        else serial.line=line;
    } else if((uint32_t)opt==0x800c5414u) { /* IOAOSSKYSETCHANNELSPEC */
        uint32_t spec[3];
        if(len!=sizeof(spec)) { error=EINVAL; goto out; }
        memcpy(spec,data,sizeof(spec));
        /* 24A446 H4 (0x10026fef0..10026ff1c) requests 1024, 63, 63.
         * Do not silently accept a different protocol or unbounded pools. */
        if(spec[0]!=1024 || spec[1]!=63 || spec[2]!=63) { error=EINVAL; goto out; }
        if(sk.creating) { error=EBUSY; goto out; }
        if(sk.ncd) goto out; /* exact same spec; already configured */
        pid_t pid=sk.pid;
        sk.creating=true;
        lck_mtx_unlock(&serial_lock);
        nexus_controller_t ncd=NULL;
        kern_pbufpool_t pool=NULL;
        uuid_t provider,instance;
        error=bt_sk_create(spec,pid,&ncd,provider,instance,&pool);
        lck_mtx_lock(&serial_lock);
        if(!error) {
            /* The disconnect waiter owns teardown if it arrived in create. */
            sk.ncd=ncd; sk.pool=pool;
            uuid_copy(sk.provider,provider);
            uuid_copy(sk.instance,instance);
            memcpy(sk.spec,spec,sizeof(spec));
            error=sk_owner_locked(unit,info);
        }
        sk.creating=false;
        wakeup(&sk.creating);
        printf("PLJ110 BT: UART.SK spec bytes=%u slots=%u/%u errno=%d\n",spec[0],spec[1],spec[2],error);
    } else error=ENOPROTOOPT;
out:
    lck_mtx_unlock(&serial_lock);
    return error;
}

static errno_t sk_getopt(kern_ctl_ref ref __unused,u_int32_t unit,void *info,int opt,void *data,size_t *len)
{
    if(!len) return EINVAL;
    lck_mtx_lock(&serial_lock);
    int error=sk_owner_locked(unit,info);
    if(!error) {
        const void *source=NULL;
        size_t size=0;
        switch((uint32_t)opt) {
        case 0x40487413u: source=&serial.line; size=sizeof(serial.line); break;
        case 0x40105412u: source=sk.instance; size=sizeof(sk.instance); break;
        case 0x400c5413u: source=sk.spec; size=sizeof(sk.spec); break;
        default: error=ENOPROTOOPT; break;
        }
        if(!error && source!=&serial.line && !sk.ncd) error=ENXIO;
        if(!error && data && *len<size) error=EINVAL;
        if(!error) {
            if(data) memcpy(data,source,size);
            *len=size;
        }
    }
    lck_mtx_unlock(&serial_lock);
    return error;
}

int plj110_bt_uart_sk_register(void)
{
    struct kern_ctl_reg reg={
        .ctl_flags=CTL_FLAG_REG_SOCK_STREAM,
        .ctl_connect=sk_connect,.ctl_disconnect=sk_disconnect,.ctl_send=sk_send,
        .ctl_setopt=sk_setopt,.ctl_getopt=sk_getopt,
    };
    strlcpy(reg.ctl_name,"com.apple.uart.sk.bluetooth",sizeof(reg.ctl_name));
    int error=ctl_register(&reg,&plj110_sk_ctl);
    lck_mtx_lock(&serial_lock);
    if(!error && !plj110_sk_ctl) error=ENXIO;
    plj110_sk_registered=!error;
    lck_mtx_unlock(&serial_lock);
    printf("PLJ110 BT: UART.SK control register errno=%d\n",error);
    return error;
}

/* Registration is not channel readiness, HCI traffic or a paired link. */
static int sk_registered_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    lck_mtx_lock(&serial_lock);
    int value=plj110_sk_registered;
    lck_mtx_unlock(&serial_lock);
    return SYSCTL_OUT(req,&value,sizeof(value));
}
SYSCTL_PROC(_kern,OID_AUTO,plj110_bt_uart_sk,CTLTYPE_INT|CTLFLAG_RD|CTLFLAG_LOCKED,NULL,0,
    sk_registered_sysctl,"I","MT6653 UART.SK kernel control registered");
