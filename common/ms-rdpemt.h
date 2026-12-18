/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * MS-RDPEMT : Definitions from [MS-RDPEMT]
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
 * References to MS-RDPEMT are currently correct for v20240423 of that
 * document
 */

#if !defined(MS_RDPEMT_H)
#define MS_RDPEMT_H

/* RDP_TUNNEL_HEADER (2.2.1.1): Action is the low 4 bits of the first
 * byte, Flags the high 4 bits */
#define RDPTUNNEL_HEADER_SIZE               4
#define RDPTUNNEL_ACTION_CREATEREQUEST      0x0
#define RDPTUNNEL_ACTION_CREATERESPONSE     0x1
#define RDPTUNNEL_ACTION_DATA               0x2

/* RDP_TUNNEL_SUBHEADER SubHeaderType (2.2.1.1.1) */
#define TYPE_ID_AUTODETECT_REQUEST          0x00
#define TYPE_ID_AUTODETECT_RESPONSE         0x01

/* RDP_TUNNEL_CREATEREQUEST (2.2.2.1): RequestID, Reserved,
 * SecurityCookie */
#define RDPTUNNEL_CREATEREQUEST_SIZE        24
/* RDP_TUNNEL_CREATERESPONSE (2.2.2.2): HrResponse */
#define RDPTUNNEL_CREATERESPONSE_SIZE       4

#endif /* MS_RDPEMT_H */
