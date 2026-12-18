package org.defjamffny.android;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Typeface;
import android.graphics.Paint;
import android.view.View;

/** Native accepted-present measurements. Never estimates FPS from display Hz. */
final class FrameHudView extends View {
    private final Paint paint=new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Typeface typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL);
    private String rate="-- FPS";
    private int style, lastRate=-1;
    FrameHudView(Context context){super(context);setFocusable(false);setClickable(false);}
    private float dp(float n){return n*getResources().getDisplayMetrics().density;}
    void setStyle(int value){
        int next=value==1||value==2?value:0;
        if(style!=next){style=next;invalidate();}
    }
    void update(float[] sample){
        if(sample==null || sample.length==0)return;
        float measured=sample.length>8 && sample[8]>0 ? sample[8] : sample[0];
        int fps=Float.isFinite(measured)&&measured>0 ? Math.round(measured) : -1;
        if(lastRate==fps)return;
        lastRate=fps;
        rate=fps>0?fps+" FPS":"-- FPS";
        setContentDescription(rate);
        invalidate();
    }
    @Override protected void onDraw(Canvas c){
        super.onDraw(c);
        float w=getWidth(),h=getHeight();
        if(w<=0||h<=0)return;
        boolean gold=style==2,classic=style==1;
        paint.setStyle(Paint.Style.FILL);
        paint.setColor(gold?0xe8100e0b:0xe8101318);
        float r=dp(classic?9:5);
        c.drawRoundRect(0,0,w,h,r,r,paint);
        if(gold){
            paint.setColor(0xffffc552);
            c.drawRoundRect(dp(5),dp(6),dp(8),h-dp(6),dp(1),dp(1),paint);
        }else if(classic){
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(dp(1));paint.setColor(0xffb89a56);
            c.drawRoundRect(dp(1),dp(1),w-dp(1),h-dp(1),r,r,paint);
            paint.setStyle(Paint.Style.FILL);
        }
        paint.setTypeface(gold?Typeface.DEFAULT_BOLD:typeface);
        paint.setTextAlign(Paint.Align.CENTER);
        paint.setColor(gold?0xffffc552:0xffe5e9ed);
        float size=dp(gold?19:classic?16:11);
        paint.setTextSize(size);
        float fit=Math.min((w-dp(gold?20:10))/paint.measureText(rate),(h-dp(4))/(paint.descent()-paint.ascent()));
        if(fit<=0)return;
        if(fit<1)paint.setTextSize(size*fit);
        c.drawText(rate,w/2+(gold?dp(3):0),(h-paint.ascent()-paint.descent())/2,paint);
    }
}
