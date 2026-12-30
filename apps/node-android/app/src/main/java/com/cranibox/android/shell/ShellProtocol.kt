package com.cranibox.android.shell

import android.os.Binder
import android.os.Bundle
import android.os.IBinder
import android.os.Parcel
import android.view.Surface

/** Deliberately small Binder surface: no arbitrary shell commands or primary-display input. */
object ShellProtocol {
    const val DESCRIPTOR = "com.cranibox.android.ICraniboxShell"
    const val CALL = IBinder.FIRST_CALL_TRANSACTION
    const val IDENTITY = "identity"
    const val DISPLAY = "display"
    const val STROKE = "stroke"
    const val TOUCH = "touch"
    const val SCROLL = "scroll"
    const val KEY = "key"
    const val TYPE = "type"
    const val TASKS = "tasks"
    const val FOCUS = "focus"
    const val OPEN = "open"
    const val RELEASE = "release"
    const val EXIT = "exit"
    const val PAUSE = "pause"
    const val MAIN_POLICY = "main_policy"
    const val MAIN_MIRROR_START = "main_mirror_start"
    const val MAIN_MIRROR_STOP = "main_mirror_stop"
    const val MAIN_TOUCH = "main_touch"
    const val MAIN_SCROLL = "main_scroll"
    const val MAIN_KEY = "main_key"
    const val MAIN_TYPE = "main_type"
    const val INSTALL_APK = "install_apk"

    const val KEY_OK = "ok"
    const val KEY_ERROR = "error"
    const val KEY_ERROR_CODE = "error_code"
    const val ERR_PERMISSION = "permission_denied"
    const val ERR_PAUSED = "paused"
    const val ERR_FAILED = "failed"
}

class ShellClient(val binder: IBinder) {
    fun call(action: String, args: Bundle = Bundle(), surface: Surface? = null): Bundle {
        val input = Parcel.obtain()
        val output = Parcel.obtain()
        try {
            input.writeInterfaceToken(ShellProtocol.DESCRIPTOR)
            input.writeString(action)
            input.writeBundle(args)
            input.writeParcelable(surface, 0)
            check(binder.transact(ShellProtocol.CALL, input, output, 0)) { "helper protocol unavailable" }
            output.readException()
            return output.readBundle(ShellClient::class.java.classLoader) ?: Bundle.EMPTY
        } finally {
            input.recycle()
            output.recycle()
        }
    }
}

abstract class ShellBinder(private val appUid: Int) : Binder() {
    override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
        if (code != ShellProtocol.CALL) return super.onTransact(code, data, reply, flags)
        if (getCallingUid() != appUid) throw SecurityException("only the owning app may control the helper")
        data.enforceInterface(ShellProtocol.DESCRIPTOR)
        val action = data.readString() ?: throw IllegalArgumentException("action required")
        val args = data.readBundle(ShellBinder::class.java.classLoader) ?: Bundle.EMPTY
        @Suppress("DEPRECATION")
        val surface = data.readParcelable<Surface>(ShellBinder::class.java.classLoader)
        val identity = clearCallingIdentity()
        try {
            val result = execute(action, args, surface)
            reply?.writeNoException()
            reply?.writeBundle(result)
        } catch (t: Throwable) {
            val cause = if (t is java.lang.reflect.InvocationTargetException && t.targetException != null) {
                t.targetException
            } else t
            android.util.Log.e("CraniboxShell", "Helper action '$action' failed: ${cause.javaClass.simpleName}: ${cause.message}", cause)
            when (cause) {
                is SecurityException, is IllegalArgumentException, is IllegalStateException, is UnsupportedOperationException -> throw cause
                else -> throw IllegalStateException(cause.message ?: cause.javaClass.simpleName)
            }
        } finally {
            restoreCallingIdentity(identity)
            surface?.release()
        }
        return true
    }

    abstract fun execute(action: String, args: Bundle, surface: Surface?): Bundle
}
