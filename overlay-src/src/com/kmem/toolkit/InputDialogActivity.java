package com.kmem.toolkit;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.os.Bundle;
import android.text.InputType;
import android.view.WindowManager;
import android.widget.EditText;

public class InputDialogActivity extends Activity {
    private AlertDialog dialog;
    private boolean delivered = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        showPrompt(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (dialog != null && dialog.isShowing()) {
            dialog.dismiss();
        }
        delivered = false;
        showPrompt(intent);
    }

    private void notifyClosedIfNeeded() {
        if (!delivered) {
            delivered = true;
            OverlayService.deliverInputClosed(getApplicationContext());
        }
    }

    private void showPrompt(Intent intent) {
        final String reqId = intent != null ? intent.getStringExtra("reqId") : "";
        String title = intent != null ? intent.getStringExtra("title") : "輸入";
        String hint = intent != null ? intent.getStringExtra("hint") : "";
        String initial = intent != null ? intent.getStringExtra("initial") : "";
        boolean numeric = intent != null && intent.getBooleanExtra("numeric", false);

        final EditText et = new EditText(this);
        et.setSingleLine(true);
        et.setHint(hint != null ? hint : "");
        if (initial != null && !initial.isEmpty()) {
            et.setText(initial);
            et.setSelection(initial.length());
        }
        if (numeric) {
            et.setInputType(InputType.TYPE_CLASS_NUMBER
                    | InputType.TYPE_NUMBER_FLAG_DECIMAL
                    | InputType.TYPE_NUMBER_FLAG_SIGNED);
        } else {
            et.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        }

        dialog = new AlertDialog.Builder(this)
                .setTitle(title != null ? title : "輸入")
                .setView(et)
                .setPositiveButton("確定", (d, w) -> {
                    String val = et.getText() != null ? et.getText().toString().trim() : "";
                    delivered = true;
                    OverlayService.deliverInputResult(getApplicationContext(), reqId, val);
                    finish();
                })
                .setNegativeButton("取消", (d, w) -> {
                    notifyClosedIfNeeded();
                    finish();
                })
                .setOnCancelListener(d -> {
                    notifyClosedIfNeeded();
                    finish();
                })
                .create();

        if (dialog.getWindow() != null) {
            dialog.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE);
        }
        dialog.show();
        et.requestFocus();
    }

    @Override
    protected void onDestroy() {
        notifyClosedIfNeeded();
        if (dialog != null && dialog.isShowing()) {
            dialog.dismiss();
        }
        super.onDestroy();
    }
}
