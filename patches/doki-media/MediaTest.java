import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.*;
import android.media.*;
import android.os.*;
import android.hardware.camera2.params.*;
import android.util.Size;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.*;

public class MediaTest {
    public static void main(String[] args) throws Exception {
        Looper.prepareMainLooper();
        Class<?> t = Class.forName("android.app.ActivityThread");
        Object instance = t.getMethod("systemMain").invoke(null);
        Context sys = (Context)t.getMethod("getSystemContext").invoke(instance);
        Context ctx = new android.content.ContextWrapper(sys.createPackageContext("com.android.shell",0)) {
            public String getOpPackageName(){return "com.android.shell";}
            public android.content.AttributionSource getAttributionSource(){return new android.content.AttributionSource.Builder(android.os.Process.myUid()).setPackageName("com.android.shell").build();}
        };
        new Thread(() -> {
            try {run(ctx, args); System.exit(0);}
            catch (Throwable ex) {ex.printStackTrace(); System.exit(1);}
        }).start();
        Looper.loop();
    }
    static void run(Context ctx,String[] args)throws Exception{
        if(args[0].equals("tone") || args[0].equals("silent")){
            final int sr=48000;
            AudioAttributes attr = new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build();
            AudioFormat fmt=new AudioFormat.Builder().setSampleRate(sr).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).setEncoding(AudioFormat.ENCODING_PCM_16BIT).build();
            AudioTrack track=((AudioTrack.Builder) AudioTrack.Builder.class.getMethod("setContext", Context.class).invoke(new AudioTrack.Builder(), ctx)).setAudioAttributes(attr).setAudioFormat(fmt).setBufferSizeInBytes(sr).build();
            try{
                track.play();
                short[] pcm=new short[2*sr/10];
                for(int piece=0;piece<36;piece++){
                    int side=piece<12?0:piece<24?1:2;
                    for(int i=0;i<sr/10;i++){
                        double phase=2*Math.PI*(side==0?700:side==1?550:660)*i/sr;
                        double envelope=Math.min(1.0,Math.min(i,sr/10-1-i)/240.0);
                        short x=(short)(args[0].equals("tone") && piece%6<4 ? 2700*envelope*Math.sin(phase):0);
                        pcm[i*2]=(short)(side==1?0:x);pcm[i*2+1]=(short)(side==0?0:x);
                    }
                    int n=track.write(pcm,0,pcm.length); if(n<=0)throw new IllegalStateException("PCM write "+n);
                    if(piece==10)System.out.println("Routed output type "+track.getRoutedDevice().getType());
                }
                Thread.sleep(260);
                track.stop();
            }finally{track.release();}
            return;
        }
        CameraManager mgr=CameraManager.class.getConstructor(Context.class).newInstance(ctx);
        String id=args.length>1 ? args[1] : "0";
        CameraCharacteristics c=mgr.getCameraCharacteristics(id);
        if (args[0].equals("pair")) {
            int count=0;
            for (CaptureRequest.Key<?> key : c.getAvailableCaptureRequestKeys()) {
                if (key.getName().equals("com.mediatek.multicamfeature.multiCamFeatureMode")) count++;
            }
            System.out.println("Device "+Build.DEVICE+" physical IDs "+c.getPhysicalCameraIds()+" feature keys "+count);
            if ((!Build.DEVICE.equals("RE8DDCL1") && !Build.DEVICE.equals("doki")) ||
                !c.getPhysicalCameraIds().containsAll(Arrays.asList("0","2")) || count==0)
                    throw new IllegalStateException("Pair detection failed");
            return;
        }
        int max=c.get(CameraCharacteristics.FLASH_INFO_STRENGTH_MAXIMUM_LEVEL);
        System.out.println("Maximum "+max+" default "+c.get(CameraCharacteristics.FLASH_INFO_STRENGTH_DEFAULT_LEVEL));
        if(args[0].equals("info"))return;
        if(max!=6)throw new IllegalStateException("Unexpected capabilities");
        try{
            for(int i=1;i<=max;i++){
                mgr.turnOnTorchWithStrengthLevel(id,i);
                Thread.sleep(160);
                int seen=mgr.getTorchStrengthLevel(id);
                System.out.println("Requested "+i+" got "+seen);
                if(seen!=i)throw new IllegalStateException("Mismatch");
            }
        }finally{mgr.setTorchMode(id,false);}
        System.out.println("After off "+mgr.getTorchStrengthLevel(id));
    }
}
