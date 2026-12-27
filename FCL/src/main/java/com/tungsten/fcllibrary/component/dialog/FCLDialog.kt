package com.tungsten.fcllibrary.component.dialog

import android.content.Context
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import androidx.appcompat.app.AppCompatDialog
import com.tungsten.fcl.R
import com.tungsten.fcllibrary.component.theme.ThemeEngine

open class FCLDialog(context: Context) : AppCompatDialog(context) {

    private val displayManager =
        context.getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
    private var lastRotation = -1

    /**
     * 宿主 Activity 使用 sensorLandscape 且声明了 configChanges，横屏 180° 翻转时
     * orientation/screenSize 都不变，系统按约定不会派发配置变更，弹窗窗口的显示旋转
     * 不会被刷新，表现为弹窗内容倒置、而触摸命中仍按物理屏幕（看起来又是正的）。
     * 监听显示屏旋转变化后重新应用窗口沉浸参数并请求重排，让弹窗跟上翻转。
     */
    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) {
        }

        override fun onDisplayRemoved(displayId: Int) {
        }

        override fun onDisplayChanged(displayId: Int) {
            val decor = window?.decorView ?: return
            if (currentDisplayId() != displayId) return
            val rotation = currentRotation()
            if (rotation < 0 || rotation == lastRotation) return
            lastRotation = rotation
            applyFullscreen()
            decor.requestLayout()
            decor.invalidate()
            // 部分 ROM（如 MIUI / HyperOS）不随 requestLayout 刷新子窗口的旋转变换，
            // 重新提交一次窗口参数让 WindowManager 重建窗口帧
            val win = window ?: return
            if (decor.isAttachedToWindow) {
                win.windowManager.updateViewLayout(decor, win.attributes)
            }
        }
    }

    private fun currentDisplayId(): Int {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window?.decorView?.display?.displayId ?: -1
        } else {
            @Suppress("DEPRECATION")
            window?.windowManager?.defaultDisplay?.displayId ?: -1
        }
    }

    private fun currentRotation(): Int {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window?.decorView?.display?.rotation ?: -1
        } else {
            @Suppress("DEPRECATION")
            window?.windowManager?.defaultDisplay?.rotation ?: -1
        }
    }

    private fun applyFullscreen() {
        ThemeEngine.getInstance()
            .applyFullscreen(window, ThemeEngine.getInstance().getTheme().fullscreen)
    }

    init {
        applyFullscreen()
        window?.setBackgroundDrawableResource(R.drawable.dialog_background)
    }

    /**
     * 窗口失焦（返回主屏、切多任务）后系统会清除隐藏导航栏的沉浸标志，
     * 且此时持有焦点的是对话框窗口而非宿主 Activity，Activity 侧的重新应用不会触发，
     * 须在此重获焦点时自行恢复，否则导航栏保持显示并遮挡对话框底部
     */
    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            applyFullscreen()
        }
    }

    override fun show() {
        super.show()
        // show() 内完成 addView，此时 decorView 已挂到窗口，可读取实际显示方向
        lastRotation = currentRotation()
        displayManager?.unregisterDisplayListener(displayListener)
        displayManager?.registerDisplayListener(displayListener, Handler(Looper.getMainLooper()))
    }

    override fun dismiss() {
        displayManager?.unregisterDisplayListener(displayListener)
        super.dismiss()
    }
}
