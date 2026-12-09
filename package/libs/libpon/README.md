# libpon

The client library of the kernel's `pon` generic netlink family
(`include/uapi/linux/pon.h`) and of the `gem` link kind
(`include/uapi/linux/pon_link.h`). License LGPL-2.1-only.

The library runs no event loop and writes no log. A caller waits on
`pon_event_fd()` in its own loop and calls `pon_event_process()` when the
descriptor is readable. Every request returns 0 or a negative errno;
`pon_error()` gives the kernel's extended acknowledgement text.

The ABI is not stable yet. The soname is `libpon.so.1`.

## Users

- `pon-tool` (`package/network/utils/pon-tool`)
- `omcid` (`package/network/services/omcid`)

## API

Header `<libpon/pon.h>`.

| Group | Calls |
|---|---|
| Connection | `pon_open`, `pon_close`, `pon_error`, `pon_event_fd`, `pon_event_process` |
| Device | `pon_dev_dump`, `pon_dev_get`, `pon_dev_set` |
| Keys | `pon_dev_msk_set`, `pon_bcast_key_set`, `pon_bcast_key_del` |
| T-CONT | `pon_tcont_set`, `pon_tcont_del`, `pon_tcont_get`, `pon_tcont_dump` |
| GEM port | `pon_gem_new`, `pon_gem_del`, `pon_gem_get`, `pon_gem_dump` |
| 802.1p mapper rule | `pon_gem_map_new`, `pon_gem_map_del`, `pon_gem_map_dump` |
| Alarms | `pon_alarm_get`, `pon_alarm_dump` |
| Counters | `pon_stats_get`, `pon_stats_dump`, `pon_fec_get`, `pon_tc_stats_get`, `pon_tc_stats_has`, `pon_omci_stats_get` |
| OMCI channel | `pon_omci_open`, `pon_omci_close`, `pon_omci_fd`, `pon_omci_send`, `pon_omci_recv` |
| GEM and gem-mapper link kinds | `pon_gem_link_add`, `pon_mapper_link_add`, `pon_gem_link_del` |
| Netlink runner | `pon_nl_open`, `pon_nl_close`, `pon_nl_run`, `pon_nl_error` |
| Names | `pon_mode_name`, `pon_ploam_state_name`, `pon_ploam_state_name_mode`, `pon_alarm_name`, `pon_event_type_name`, `pon_gem_dir_name`, `pon_gem_key_ring_name`, `pon_tc_group_name`, `pon_tc_stat_name`, `pon_tc_group_value`, `pon_mode_value`, `pon_gem_dir_value`, `pon_gem_key_ring_value` |
| Identity text | `pon_serial_parse`, `pon_serial_format`, `pon_hex_parse`, `pon_number_parse` |

Every object call takes the device id. A dump takes a device id or
`PON_DEV_ANY`. A notification reaches the callback of
`struct pon_notify_ops` decoded and unfiltered; the caller picks its
device.

The dumps of the T-CONTs, the GEM ports, the mapper rules and the
counters send the device id to the kernel, which then lists that device
only and answers `-ENODEV` when it does not exist. The kernel marks such a
dump when an object joined or left the list between two parts of it. The
call then returns `-EINTR`: the callback saw an object twice or missed
one, and the caller repeats the dump.

`pon_nl_run()` does not return `-EINTR`. It sets `interrupted` in
`struct pon_nl`, and the caller decides.

`pon_nl_run()` reads to the answer of its own request, matched by
sequence number, so the acknowledgement of a do request that comes in a
second datagram is never taken for the answer to the next request.

## Device settings

`pon_dev_get()` and `pon_dev_dump()` fill `struct pon_dev_info`.
`pon_dev_set()` sends `struct pon_dev_config`. Both carry the bitmap
`has` of `PON_DEV_F_` flags. In a reply a flag says that the kernel sent
the attribute, so an attribute that is absent differs from one that is 0.
In a request the library sends only the members whose flag is set.

| Flag | Attribute | `dev-get` | `dev-set` |
|---|---|---|---|
| `PON_DEV_F_IFINDEX` | `ifindex` | yes | |
| `PON_DEV_F_MODE` | `mode` | yes | yes |
| `PON_DEV_F_MODES_CAP` | `modes-cap` | yes | |
| `PON_DEV_F_MAX_TCONTS` | `max-tconts` | yes | |
| `PON_DEV_F_MAX_GEMS` | `max-gems` | yes | |
| `PON_DEV_F_PLOAM` | `ploam-state` | yes | |
| `PON_DEV_F_ENABLE` | `enable` | yes | yes |
| `PON_DEV_F_RESPONSE_TIME` | `response-time` | yes | |
| `PON_DEV_F_SERIAL` | `serial` | yes | yes |
| `PON_DEV_F_REGISTRATION_ID` | `registration-id` | | yes |
| `PON_DEV_F_DISABLED` | `disabled` | yes | yes |
| `PON_DEV_F_OMCC`, `PON_DEV_F_OMCC_READY` | `omcc-ready` | yes | |

`omcc-ready` says whether the OMCC can carry a PDU. It has two flags and
no member: `PON_DEV_F_OMCC` says that the kernel reports it, and
`PON_DEV_F_OMCC_READY` that it is ready. When both are clear, the kernel
does not know, and O5 is all that a caller can go by.

`registration-id` carries the registration ID of ITU-T G.9807.1, at most
`PON_REGID_MAX` (36) bytes. For a device in the G-PON mode it carries the
PLOAM password of ITU-T G.984.3, at most `PON_PASSWORD_MAX` (10) bytes;
the kernel pads a shorter one with zeros and answers `-ERANGE` to a
longer one. `pon_registration_id_max()` gives the limit of a mode.
`pon_dev_set()` refuses a longer password itself when the request sets
the G-PON mode. `pon-tool` sets it with `pon dev set <dev-id> password
<hex>`.

`disabled` is 1 when the OLT disabled the ONU, the emergency stop state
O7 of ITU-T G.9807.1. The attribute is a flag: the kernel sends it in O7
only, and `pon_dev_set()` sends it for `disabled` 1 and refuses 0 with
`-EINVAL`, because only the OLT takes the ONU out of O7. The kernel does
not keep the state over a reboot. The caller stores it and sends it
again before it starts the link. One request can carry `disabled` and
`enable 1` for a link that is not enabled. The kernel answers `-EBUSY`
to `disabled` while the link is enabled.

The kernel also answers `-EBUSY` to a `serial` or a `mode` that differs
from the one in use while the link is enabled. A caller that changes
them sends `enable 0` first.

`pon-tool` prints the attribute in `pon dev` and sets it with
`pon dev set <dev-id> disabled 1`.

## Keys of the OMCI authentication

`pon_dev_msk_set()` sends `msk-set`: it hands the master session key of an
OMCI authentication (ITU-T G.988 clause 9.13.11) to the device, which
derives its integrity keys and its KEK from it. `pon_bcast_key_set()` sends
`bcast-key-set` with a broadcast key, as the OLT wrote it into the broadcast
key table (encrypted with the KEK), for key index 1 or 2;
`pon_bcast_key_del()` sends it without a key and clears the index. Both
commands are write only: no reply carries a key. The kernel answers
`-ENETDOWN` to a key outside O5 and `-EOPNOTSUPP` for a device that takes
none.

## Events

`struct pon_event` holds the type of an event and one member for each
value the kernel may send with it: `alloc_id` for the T-CONT events,
`depth`, `image` and `calls` for a reboot request, `calls` for a MIB
reset request. `calls` is the condition on calls in progress, an
`enum pon_reboot_calls` value. The bitmap `has` of
`PON_EVENT_F_` flags says which of them the notification carried, so an
image that is absent differs from image 0, the committed image.
The events `omcc-up` and `omcc-down` carry no value. They say that
`omcc-ready` of the device changed. A repeat of the same state sends none.

## Counters of the TC layer

`pon_tc_stats_get()` sends `tc-stats-get` and fills `struct pon_tc_stats`.
The kernel sends the counters in four groups. Three of them hold the
counters of one managed entity of ITU-T G.988 each. The fourth one, `gtc`,
belongs to a device in the G-PON mode and has no managed entity:

| Group | Managed entity | Counters |
|---|---|---|
| `xgtc` | 344, clause 9.2.15 | HEC errors, key errors, XGEM totals, losses of downstream synchronisation |
| `ploam-ds` | 345, clause 9.2.16 | MIC errors, PLOAM messages received by type |
| `ploam-us` | 346, clause 9.2.17 | PLOAM messages sent by type |
| `gtc` | none, ITU-T G.984.3 clause 8.1 | downstream frames, BIP errors, GEM headers with corrected and uncorrectable errors |

The argument `groups` names the groups to read, bit N for the
`enum pon_tc_stats_group` value N. `PON_TC_GROUPS_ALL` reads all of them.

The member `group` is an array, indexed by `enum pon_tc_stats_group`.
Each group holds an array `counter`. Its index is the attribute value of
the counter in the attribute set of its group in `<linux/pon.h>`, for
example `PON_A_XGTC_STATS_LODS_EVENTS`. A new counter of the family can
change the size of the arrays, so the library and its users need a new
build. Each counter is a 64 bit total that does not go back.

The kernel leaves out a counter that the device does not keep, and a
group that holds none. `pon_tc_stats_has()` tells whether the reply
carried a counter. A counter that is absent reads 0 in the array, so a
caller must ask `pon_tc_stats_has()` before it reports a value.

`pon_tc_group_name()` and `pon_tc_stat_name()` give the names that the
netlink specification writes, `xgtc` and `psbd-hec-errors` for example.
`pon_tc_group_value()` turns a group name back into its value.

`pon-tool` prints the counters that the reply carried with
`pon tc-stats <dev-id> [group ...]`.

## Counters of the OMCI channel

`pon_omci_stats_get()` sends `omci-stats-get` and fills
`struct pon_omci_stats`. The kernel keeps these counters itself, for
every device:

- `rx` and `tx`, the PDUs in each direction;
- `rx_dropped`, the PDUs that reached no owner;
- `rx_errors`, the PDUs that failed the integrity check;
- `tx_errors`, the PDUs that the MAC refused.

`omci-mic-errors` of the `ploam-ds` group is not one of them. It is the
OMCI MIC error count of ME 345. `pon-tool` prints the counters with
`pon omci-stats <dev-id>`.

## OMCI channel

The kernel carries the OMCI PDUs of a device over the family. One socket
owns the channel of a device. It receives every PDU of the device and is
the only socket that may send.

`pon_omci_open()` opens a socket of its own, separate from the socket
of `pon_open()`, and sends `omci-register` for the device. The kernel
answers `-EBUSY` when another socket owns the channel. The registration
ends when the socket closes, so `pon_omci_close()` gives the channel up
and a caller that restarts registers again.

A PDU starts at the transaction correlation id and ends with the message
contents. It has no integrity field in either direction, because the MAC
adds the MIC and checks it. A baseline PDU is 44 bytes. An extended PDU is
the header of 10 bytes and the contents, at most `PON_OMCI_PDU_MAX` bytes,
which is 1976: ITU-T G.988 clause 11.2.5 limits an extended message to 1980
bytes, and 4 of them are the MIC.

`pon_omci_send()` sends `omci-tx` without a request for an
acknowledgement. The kernel sends an error for a PDU that it refuses, for
example while the ONU is not in O5.

`pon_omci_recv()` reads one datagram:

- It returns the length of a PDU.
- It returns 0 for a datagram that holds no PDU of the device. An error
  of `pon_omci_send()` increments `tx_refused` and sets `tx_err`.
- It returns `-EAGAIN` when nothing waits.
- It returns `-ENOBUFS` when PDUs were lost to a full socket. The OLT
  sends a request again when it gets no answer, so the caller goes on
  reading.

The socket of the channel does not share the buffer of the notification
socket. A lost PDU therefore does not make the caller read the objects
again.
