/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * MS-RDPEUDP : Definitions from [MS-RDPEUDP]
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * References to MS-RDPEUDP are currently correct for v20251121 of that
 * document. All multi-byte fields are in network byte order (2.2).
 */

#if !defined(MS_RDPEUDP_H)
#define MS_RDPEUDP_H

/* RDPUDP_FEC_HEADER (2.2.2.1) */
#define RDPUDP_FEC_HEADER_SIZE              8

/* RDPUDP_FEC_HEADER: uFlags (2.2.2.1) */
#define RDPUDP_FLAG_SYN                     0x0001
#define RDPUDP_FLAG_FIN                     0x0002
#define RDPUDP_FLAG_ACK                     0x0004
#define RDPUDP_FLAG_DATA                    0x0008
#define RDPUDP_FLAG_FEC                     0x0010
#define RDPUDP_FLAG_CN                      0x0020
#define RDPUDP_FLAG_CWR                     0x0040
#define RDPUDP_FLAG_SACK_OPTION             0x0080
#define RDPUDP_FLAG_ACK_OF_ACKS             0x0100
#define RDPUDP_FLAG_SYNLOSSY                0x0200
#define RDPUDP_FLAG_ACKDELAYED              0x0400
#define RDPUDP_FLAG_CORRELATION_ID          0x0800
#define RDPUDP_FLAG_SYNEX                   0x1000

/* The snSourceAck field of a SYN datagram (3.1.5.1.1) */
#define RDPUDP_SYN_SOURCE_ACK               0xffffffff

/* RDPUDP_SYNDATA_PAYLOAD (2.2.2.5) */
#define RDPUDP_SYNDATA_PAYLOAD_SIZE         8
#define RDPUDP_MIN_MTU                      1132
#define RDPUDP_MAX_MTU                      1232

/* RDPUDP_CORRELATION_ID_PAYLOAD (2.2.2.8) */
#define RDPUDP_CORRELATION_ID_PAYLOAD_SIZE  32
#define RDPUDP_CORRELATION_ID_SIZE          16

/* RDPUDP_SYNDATAEX_PAYLOAD (2.2.2.9) */
#define RDPUDP_SYNDATAEX_PAYLOAD_SIZE       4
#define RDPUDP_VERSION_INFO_VALID           0x0001
#define RDPUDP_PROTOCOL_VERSION_1           0x0001
#define RDPUDP_PROTOCOL_VERSION_2           0x0002
/* Data transfer then uses [MS-RDPEUDP2] */
#define RDPUDP_PROTOCOL_VERSION_3           0x0101
/* SHA-256 of the [MS-RDPBCGR] securityCookie. Only sent with version 3 */
#define RDPUDP_COOKIE_HASH_SIZE             32

#endif /* MS_RDPEUDP_H */
