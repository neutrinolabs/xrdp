/**
 * xrdp: A Remote Desktop Protocol server.
 *
 * Copyright (C) Jay Sorg 2004-2026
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
 */

/**
 * @file dechunker.h
 * @brief Dechunker functions for chunks on virtual channels - declarations
 *
 * Many places in xrdp need to dechunk data received from virtual channels.
 * This process is described in [MS-RDPBCGR] 3.1.5.2.1 (sending) and
 * 3.1.5.2.2.1 (reassembly).
 *
 *
 * @author Matt Burt
 */

#if !defined(DECHUNKER_H)
#define DECHUNKER_H

struct stream;

/* Private types */
struct vc_dechunker;   // static virtual channel dechunker
struct dyn_dechunker;  // dynamic channel dechunker

/**
 * Default limit on the size of a reassembled PDU
 *
 * The total size of a PDU is taken from the first chunk, which is
 * received from the client. A buffer of this size is allocated before
 * any more data arrives, so the size needs to be limited.
 *
 * Use vc_dechunker_set_max_pdu_size() or
 * dyn_dechunker_set_max_pdu_size() for channels which need to
 * receive larger PDUs.
 */
#define DECHUNKER_DEFAULT_MAX_PDU_SIZE (16 * 1024 * 1024)

/**
 * Returned from vc_dechunker_process_chunk()
 */
enum vc_dechunker_status
{
    E_VC_INLINE_CHUNK = 0, ///< This chunk is complete in itself
    E_VC_IN_PROGRESS,      ///< The dechunker is processing chunks
    E_VC_READY,            ///< A dechunked stream is now complete
    E_VC_ERROR             ///< An error occurred (logged)
};

/**
 * Returned from dyn_dechunker_process_data_chunk() and
 * Returned from dyn_dechunker_process_first_chunk()
 */
enum dyn_dechunker_status
{
    E_DYN_INLINE_CHUNK = 0, ///< This chunk is complete in itself
    E_DYN_IN_PROGRESS,      ///< The dechunker is processing chunks
    E_DYN_READY,            ///< A dechunked stream is now complete
    E_DYN_ERROR             ///< An error occurred (logged)
};

/**
 * Initialise a static virtual channel dechunker
 *
 * @param chan_name - Name of channel
 * @param max_chunk_size - Max size of chunks allowed on channel
 * @return vc_dechunker
 *
 * The maximum size of a reassembled PDU is initially
 * DECHUNKER_DEFAULT_MAX_PDU_SIZE
 */
struct vc_dechunker *
vc_dechunker_init(const char *chan_name, int max_chunk_size);

/**
 * Set the maximum size of a reassembled PDU for a static virtual
 * channel dechunker
 *
 * @param self dechunker
 * @param max_pdu_size Largest PDU which will be reassembled
 * @return 0 for success
 *
 * PDUs with a larger total length are skipped and an error is logged.
 * max_pdu_size may not be smaller than the max chunk size of the
 * dechunker.
 */
int
vc_dechunker_set_max_pdu_size(struct vc_dechunker *self, int max_pdu_size);

/**
 * Free a static virtual channel dechunker
 * @param self vc dechunker to free
 */
void
vc_dechunker_free(struct vc_dechunker *self);

/**
 * Process a static virtual channel chunk
 *
 * @param self dechunker
 * @param s Stream for chunk, positioned at start of chunk
 * @param flags from CHANNEL_PDU_HEADER
 * @param total_size length from CHANNEL_PDU_HEADER
 * @return status of dechunker
 *
 * If E_VC_ERROR is returned, the dechunker will ignore further PDUs
 * until the start of the next one is detected. This can be used to
 * recover from chunking errors without losing the channel entirely. It
 * is up to the caller whether to treat a dechunking error as fatal for
 * the channel or not.
 */
enum vc_dechunker_status
vc_dechunker_process_chunk(struct vc_dechunker *self,
                           struct stream *s, int flags, int total_size);
/**
 * Get the stream from a ready static virtual dechunker
 *
 * @param self static virtual channel dechunker
 * @return input stream containing completed chunk
 *
 * Ownership of the stream passes to the caller
 *
 * Resets the dechunker state so that further chunks can be processed.
 */
struct stream *
vc_dechunker_get_stream(struct vc_dechunker *self);


/**
 * Initialise a dynamic virtual channel dechunker
 *
 * @param chan_name - Name of channel
 * @return dyn_dechunker
 *
 * The maximum size of a reassembled PDU is initially
 * DECHUNKER_DEFAULT_MAX_PDU_SIZE
 */
struct dyn_dechunker *
dyn_dechunker_init(const char *chan_name);

/**
 * Set the maximum size of a reassembled PDU for a dynamic virtual
 * channel dechunker
 *
 * @param self dechunker
 * @param max_pdu_size Largest PDU which will be reassembled
 * @return 0 for success
 *
 * A DYNVC_DATA_FIRST PDU with a larger total length is treated as
 * an error.
 */
int
dyn_dechunker_set_max_pdu_size(struct dyn_dechunker *self, int max_pdu_size);

/**
 * Free a dynamic channel dechunker
 * @param self dynamic dechunker to free
 */
void
dyn_dechunker_free(struct dyn_dechunker *self);

/**
 * Process a dynamic channel DYNVC_DATA_FIRST PDU ([MS-RDPEDYC] 2.2.3.1)
 *
 * @param self dechunker
 * @param s Stream for chunk, positioned at start of data
 * @param total_size length from DYNVC_DATA_FIRST header
 * @return status of dechunker
 *
 * For PDUs of size > 1590 bytes, but < 1600, it is possible for the
 * status E_DYN_INLINE_CHUNK to be returned, as the first chunk
 * is complete in itself. This follows from [MS-RDPEDYC] 1.3.3.2.1 and
 * 2.2.3.1
 *
 * E_DYN_READY will not be returned by this call.
 *
 * On error, it is not possible to recover the stream, because of the
 * impossibility of distinguishing self-contained DATA PDUs, and
 * DATA PDUs which are part of a larger PDU.
 */
enum dyn_dechunker_status
dyn_dechunker_process_first_chunk(struct dyn_dechunker *self,
                                  struct stream *s, int total_size);

/**
 * Process a dynamic channel DYNVC_DATA PDU ([MS-RDPEDYC] 2.2.3.2)
 *
 * @param self dechunker
 * @param s Stream for chunk, positioned at start of data
 * @return status of dechunker
 *
 * On error, it is not possible to recover the stream, because of the
 * impossibility of distinguishing self-contained DATA PDUs, and
 * DATA PDUs which are part of a larger PDU.
 */
enum dyn_dechunker_status
dyn_dechunker_process_data_chunk(struct dyn_dechunker *self,
                                 struct stream *s);

/**
 * Get the stream from a ready dynamic dechunker
 *
 * @param self dynamic channel dechunker
 * @return input stream containing completed chunk
 *
 * Ownership of the stream passes to the caller
 *
 * Resets the dechunker state so that further chunks can be processed.
 */
struct stream *
dyn_dechunker_get_stream(struct dyn_dechunker *self);

/**
 * Queries a dynamic dechunker for pending data
 *
 * @param self dynamic channel dechunker
 * @return != 0 if data is stored in the dechunker
 */
int
dyn_dechunker_pending(struct dyn_dechunker *self);

#endif // DECHUNKER_H
