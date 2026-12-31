package com.dangeedums.solar.ui

import android.content.Context
import android.widget.Toast
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.ui.platform.LocalContext

private var current: Toast? = null

/** Shows [message] as a toast, replacing one still on screen so they don't queue
 *  up. Android cuts toasts to two lines: keep messages under about 80 characters. */
fun showToast(context: Context, message: String) {
    current?.cancel()
    current = Toast.makeText(context.applicationContext, message, Toast.LENGTH_LONG)
        .also { it.show() }
}

/** Toasts a one-off message held in a screen's state. [onShown] must clear it, so
 *  it isn't repeated when the screen is reopened. */
@Composable
fun ToastEffect(message: String?, onShown: () -> Unit) {
    val context = LocalContext.current
    LaunchedEffect(message) {
        if (message != null) {
            showToast(context, message)
            onShown()
        }
    }
}
