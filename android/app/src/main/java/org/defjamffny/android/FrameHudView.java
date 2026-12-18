package org.defjamffny.android;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Typeface;
import android.graphics.Paint;
import android.view.View;
import java.util.Locale;

/** Native accepted-present measurements. Never estimates FPS from display Hz. */
final class FrameHudView extends View {
    private final Paint paint=new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Typeface typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL);
    private String rate = "-- FPS", detail = "-- ms  |  p99 --", compactRate = "-- FPS";
    private int style;
    void setStyle(int next) {
        if (style != next) { style=next; invalidate(); }
    }
    FrameHudView(Context context){super(context);setFocusable(false);setClickable(false);}
    private float dp(float n){return n*getResources().getDisplayMetrics().density;}
    void update(float[] values){
        if(values==null||values.length<6)return;
        float fps=values[0],mean=values[1],p99=values[3];
        compactRate=fps>.1f?Math.round(fps)+" FPS":"-- FPS";
        rate=fps>.1f?String.format(Locale.US,"%.1f FPS",fps):"-- FPS";
        detail=mean<=0?"-- ms  |  p99 --":String.format(Locale.US,"%.1f ms  |  p99 %s",mean,Float.isInfinite(p99)?">800":String.format(Locale.US,"%.1f",p99));
        if (values.length>=9 && values[8]>0) {
            rate=Math.round(fps)+" → "+Math.round(values[8])+" FPS";
            compactRate=rate;
        }
        if(values.length>=10 && values[9]>0 && values[9]<5){
            int state=(int)values[9];
            String status=state==1?UiText.tr("standby","espera","espera"):
                state==2?UiText.tr("set 30/60","use 30/60","usa 30/60"):
                state==3?UiText.tr("display Hz","Hz da tela","Hz pantalla"):
                UiText.tr("scene","cena","escena");
            if(state==4)switch((int)values[7]){
                case 6: status="buffer";break;
                case 7: status="capture";break;
                case 13: status="GPU copy";break;
                case 14: status="scissor";break;
                case 8: status=">65 ms";break;
                case 9: status=UiText.tr("filter","filtro","filtro");break;
                case 10: status=UiText.tr("no pose","sem pose","sin pose");break;
                case 11: status=UiText.tr("no motion","sem movimento","sin movimiento");break;
                case 12: status=UiText.tr("match <75%","pares <75%","pares <75%");break;
            }
            compactRate+=" | "+status;
            detail+=" | "+status;
        }
        setContentDescription(rate+", "+detail);invalidate();
    }
    @Override protected void onDraw(Canvas c){
        super.onDraw(c);
        float w=getWidth(),h=getHeight();
        if (style == 2) {
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0xd9100e0b);
            c.drawRoundRect(0,0,w,h,dp(6),dp(6),paint);
            paint.setColor(0xffffc552);
            c.drawRoundRect(dp(4),dp(6),dp(7),h-dp(6),dp(1),dp(1),paint);
            paint.setTypeface(Typeface.DEFAULT_BOLD);
            paint.setTextSize(dp(19));
            float measured=paint.measureText(compactRate);
            if (measured>w-dp(17) && w>dp(17)) paint.setTextSize(dp(19)*(w-dp(17))/measured);
            c.drawText(compactRate,(w+dp(6)-paint.measureText(compactRate))/2,
                    (h-paint.ascent()-paint.descent())/2,paint);
            return;
        }
        if (style == 0) {
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0xe8101318);
            c.drawRoundRect(0, 0, w, h, dp(5), dp(5), paint);
            paint.setTypeface(typeface);
            paint.setTextSize(dp(11));
            paint.setColor(0xffe5e9ed);
            float width = paint.measureText(compactRate);
            if (width > w - dp(8)) paint.setTextSize(paint.getTextSize() * (w - dp(8)) / width);
            c.drawText(compactRate, (w - paint.measureText(compactRate)) / 2,
                    (h - paint.ascent() - paint.descent()) / 2, paint);
            return;
        }
        paint.setStyle(Paint.Style.FILL);paint.setColor(0xe8101318);c.drawRoundRect(0,0,w,h,dp(12),dp(12),paint);
        paint.setStyle(Paint.Style.STROKE);paint.setStrokeWidth(dp(1));paint.setColor(0xff8a713c);c.drawRoundRect(dp(.5f),dp(.5f),w-dp(.5f),h-dp(.5f),dp(12),dp(12),paint);
        paint.setStyle(Paint.Style.FILL);paint.setTypeface(typeface);paint.setTextSize(dp(19));
        paint.setColor(0xffe5e9ed);if(paint.measureText(rate)>w-dp(24))paint.setTextSize(Math.max(dp(10),paint.getTextSize()*(w-dp(24))/paint.measureText(rate)));c.drawText(rate,dp(12),dp(25),paint);
        paint.setColor(0xffb8bec7);paint.setTextSize(dp(10));c.drawText(detail,dp(12),dp(42),paint);
    }
}
