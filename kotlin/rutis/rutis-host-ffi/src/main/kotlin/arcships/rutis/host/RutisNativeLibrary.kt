package arcships.rutis.host

import com.sun.jna.Callback
import com.sun.jna.IntegerType
import com.sun.jna.Library
import com.sun.jna.Native
import com.sun.jna.Pointer
import com.sun.jna.ptr.ByReference
import com.sun.jna.ptr.PointerByReference

/** Unsigned platform `size_t` integer type matching `Native.SIZE_T_SIZE`. */
class SizeT @JvmOverloads constructor(value: Long = 0L) : IntegerType(Native.SIZE_T_SIZE, value, true) {
    override fun toByte(): Byte = toLong().toByte()
    override fun toShort(): Short = toLong().toShort()
}

/** Out-parameter pointer for `size_t *`. */
class SizeTByReference @JvmOverloads constructor(value: Long = 0L) : ByReference(Native.SIZE_T_SIZE) {
    init {
        setValue(value)
    }

    fun setValue(value: Long) {
        if (Native.SIZE_T_SIZE == 8) {
            pointer.setLong(0L, value)
        } else {
            pointer.setInt(0L, value.toInt())
        }
    }

    fun getValue(): Long = if (Native.SIZE_T_SIZE == 8) {
        pointer.getLong(0L)
    } else {
        pointer.getInt(0L).toLong() and 0xFFFF_FFFFL
    }
}

fun interface RutisStreamCallback : Callback {
    fun invoke(frameJson: Pointer?, userdata: Pointer?)
}

fun interface RutisFastEventCallback : Callback {
    fun invoke(payload: Pointer?, payloadLen: SizeT, userdata: Pointer?, outResult: Pointer?): Int
}

fun interface RutisFastServiceCallback : Callback {
    fun invoke(
        method: Pointer?,
        methodLen: SizeT,
        payload: Pointer?,
        payloadLen: SizeT,
        userdata: Pointer?,
        outResult: Pointer?,
    ): Int
}

/** JNA binding matching every symbol declared in `crates/rutis-ffi/include/rutis_ffi.h`. */
interface RutisNativeLibrary : Library {
    fun rutis_abi_version(): Int
    fun rutis_manifest_json(): Pointer?
    fun rutis_call(handle: Long, op: String, paramsJson: String?, outErr: PointerByReference): Pointer?
    fun rutis_stream_open(handle: Long, op: String, paramsJson: String?, outErr: PointerByReference): Pointer?
    fun rutis_stream_next(stream: Pointer, timeoutMs: Long, outErr: PointerByReference): Pointer?
    fun rutis_stream_free(stream: Pointer?)
    fun rutis_stream(
        handle: Long,
        op: String,
        paramsJson: String?,
        cb: RutisStreamCallback,
        userdata: Pointer?,
        outErr: PointerByReference,
    ): Int

    fun rutis_channel_send(channel: Long, ptr: ByteArray?, len: SizeT, outErr: PointerByReference): Int
    fun rutis_channel_send_batch(
        channel: Long,
        packedPtr: ByteArray?,
        packedLen: SizeT,
        outCount: SizeTByReference?,
        outErr: PointerByReference,
    ): Int
    fun rutis_channel_recv(
        channel: Long,
        timeoutMs: Long,
        outFrame: RutisBytes.ByReference,
        outErr: PointerByReference,
    ): Int
    fun rutis_channel_recv_into(
        channel: Long,
        timeoutMs: Long,
        outBuf: ByteArray?,
        outCap: SizeT,
        outLen: SizeTByReference,
        outErr: PointerByReference,
    ): Int
    fun rutis_channel_recv_batch(
        channel: Long,
        timeoutMs: Long,
        maxFrames: SizeT,
        maxBytes: SizeT,
        outPacked: RutisBytes.ByReference,
        outErr: PointerByReference,
    ): Int
    fun rutis_channel_try_recv_batch(
        channel: Long,
        maxFrames: SizeT,
        maxBytes: SizeT,
        outPacked: RutisBytes.ByReference,
        outErr: PointerByReference,
    ): Int

    fun rutis_fast_on_sync(
        host: Long,
        event: String,
        cb: RutisFastEventCallback,
        userdata: Pointer?,
        outErr: PointerByReference,
    ): Long
    fun rutis_fast_off(host: Long, listenerId: Long, outErr: PointerByReference): Int
    fun rutis_fast_bail_into(
        host: Long,
        event: String,
        payload: ByteArray?,
        payloadLen: SizeT,
        outBuf: ByteArray?,
        outCap: SizeT,
        outLen: SizeTByReference,
        outErr: PointerByReference,
    ): Int
    fun rutis_fast_emit(
        host: Long,
        event: String,
        payload: ByteArray?,
        payloadLen: SizeT,
        outErr: PointerByReference,
    ): Int
    fun rutis_fast_service_register(
        host: Long,
        service: String,
        cb: RutisFastServiceCallback,
        userdata: Pointer?,
        outErr: PointerByReference,
    ): Int
    fun rutis_fast_service_register_methods(
        host: Long,
        service: String,
        methodsJson: String?,
        cb: RutisFastServiceCallback,
        userdata: Pointer?,
        outErr: PointerByReference,
    ): Int
    fun rutis_fast_service_unregister(host: Long, service: String, outErr: PointerByReference): Int
    fun rutis_fast_service_call_into(
        host: Long,
        service: String,
        method: String,
        payload: ByteArray?,
        payloadLen: SizeT,
        outBuf: ByteArray?,
        outCap: SizeT,
        outLen: SizeTByReference,
        outErr: PointerByReference,
    ): Int

    fun rutis_abort(abortHandle: Long)
    fun rutis_drop(handle: Long)
    fun rutis_handle_finalizer(): Pointer?
    fun rutis_bytes_alloc(len: SizeT): RutisBytes.ByValue
    fun rutis_bytes_alloc_into(len: SizeT, out: RutisBytes)
    fun rutis_bytes_free(buf: RutisBytes.ByValue)
    fun rutis_bytes_free_ptr(buf: RutisBytes)
    fun rutis_free_string(ptr: Pointer?)
    fun rutis_error_code(err: Pointer?): Int
    fun rutis_error_message(err: Pointer?): Pointer?
    fun rutis_error_json(err: Pointer?): Pointer?
    fun rutis_error_free(err: Pointer?)
}
