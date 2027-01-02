package com.hcode91.pocketkiln.relic;
import java.io.*;import java.nio.file.*;import java.util.*;import java.util.zip.*;
/** Quest games to phone games, on a small made-up game; with a real APK's path (and somewhere to write) it converts that instead. */
public final class QuestConverterTest {
 static void check(boolean b,String what){if(!b)throw new AssertionError("Quest converter: "+what);}
 static BinaryXml.Node node(String n,BinaryXml.Node...in){BinaryXml.Node x=new BinaryXml.Node(n);x.children.addAll(Arrays.asList(in));return x;}
 static BinaryXml.Node named(String n,String v){return node(n).set("name",BinaryXml.NAME,v);}
 static byte[] quest(boolean launcher)throws Exception{
  BinaryXml x=BinaryXml.read(GeneralCompatibilityTest.manifest(false));BinaryXml.Node r=node("manifest");r.attrs.add(new BinaryXml.Attr(null,"package",0,BinaryXml.STRING,0,"com.example.apes"));
  BinaryXml.Node f=node("intent-filter",named("action","android.intent.action.MAIN"),named("category","com.oculus.intent.category.VR"));if(launcher)f.children.add(named("category","android.intent.category.LAUNCHER"));
  r.children.addAll(List.of(node("uses-sdk").set("minSdkVersion",0x0101020c,BinaryXml.INT,29,null).set("targetSdkVersion",0x01010270,BinaryXml.INT,34,null),named("uses-permission","android.permission.INTERNET"),named("uses-permission","android.permission.RECORD_AUDIO"),
   named("uses-feature","android.hardware.vr.headtracking").set("required",BinaryXml.REQUIRED,true),named("uses-feature","android.hardware.microphone"),
   node("application",named("activity","com.example.Main").set("hardwareAccelerated",BinaryXml.ACCELERATED,false).set("screenOrientation",BinaryXml.ORIENTATION,BinaryXml.INT,0,null),named("uses-native-library","libopenxr_forwardloader.oculus.so").set("required",BinaryXml.REQUIRED,true))));
  r.all("application").get(0).children.get(0).children.add(f);x.root=r;return x.write();
 }
 static void apk(Path p,byte[] manifest,Map<String,byte[]> files)throws Exception{try(ZipOutputStream z=new ZipOutputStream(Files.newOutputStream(p))){z.putNextEntry(new ZipEntry("AndroidManifest.xml"));z.write(manifest);for(var e:files.entrySet()){ZipEntry t=new ZipEntry(e.getKey());if(e.getKey().endsWith(".arsc")||e.getKey().endsWith("raw.so")){t.setMethod(ZipEntry.STORED);CRC32 c=new CRC32();c.update(e.getValue());t.setCrc(c.getValue());t.setSize(e.getValue().length);}z.putNextEntry(t);z.write(e.getValue());}}}
 public static void main(String[]a)throws Exception{
  if(a.length>0){File in=new File(a[0]);QuestConverter.Game g=QuestConverter.inspect(in,36);System.out.println(g==null?"not a Quest game":g.pkg+" walk="+g.walk+" hands="+g.knowsHands+" online="+g.wasOnline+" problem="+g.problem+" metaAccount="+g.metaAccount);
   if(a.length>5){long t=System.nanoTime();QuestConverter.convert(in,new File(a[1]),Files.readAllBytes(Path.of(a[2])),Files.readAllBytes(Path.of(a[3])),Files.readAllBytes(Path.of(a[4])),Files.readAllBytes(Path.of(a[5])),g.walk,g.knowsHands,false,a.length>6 && "--original-meta".equals(a[6]),null);System.out.println("converted in "+(System.nanoTime()-t)/1000000+" ms");}return;}
  Path d=Files.createTempDirectory("quest-test-"),in=d.resolve("in.apk"),out=d.resolve("out.apk");
  try{
   byte[] big=new byte[300000];new Random(1).nextBytes(big);byte[] meta="..GorillaLocomotion..".getBytes();
   Map<String,byte[]> files=new LinkedHashMap<>();files.put("classes.dex",new byte[]{1});files.put("classes2.dex",new byte[]{2});files.put(QuestConverter.LOADER,new byte[]{9,9});files.put("lib/arm64-v8a/raw.so",big);files.put("resources.arsc",new byte[]{1,2,3});files.put("assets/x/déjà.bin",big);files.put("META-INF/CERT.RSA",new byte[]{1});files.put("META-INF/services/keep",new byte[]{4});files.put("assets/bin/Data/Managed/Metadata/global-metadata.dat",meta);
   for(boolean launcher:new boolean[]{true,false}){
    apk(in,quest(launcher),files);byte[] before=Files.readAllBytes(in);
    QuestConverter.Game g=QuestConverter.inspect(in.toFile(),34);check(g!=null&&g.problem==null&&g.walk.equals("arms")&&!g.knowsHands&&g.wasOnline&&!g.metaAccount&&g.pkg.equals("com.example.apes"),"recognised");
    check(QuestConverter.inspect(in.toFile(),28).problem!=null,"too new for the phone");
    QuestConverter.convert(in.toFile(),out.toFile(),new byte[]{7},new byte[]{8},new byte[]{6},new byte[]{5},"arms",false,true,null);check(Arrays.equals(before,Files.readAllBytes(in)),"the original is untouched");
    try(ZipFile z=new ZipFile(out.toFile())){
     java.util.function.Function<String,byte[]> get=n->{try{return z.getInputStream(z.getEntry(n)).readAllBytes();}catch(Exception e){throw new AssertionError(n,e);}};
     check(Arrays.equals(get.apply(QuestConverter.LOADER),new byte[]{7})&&Arrays.equals(get.apply("classes3.dex"),new byte[]{8})&&Arrays.equals(get.apply("classes4.dex"),new byte[]{6})&&Arrays.equals(get.apply("classes2.dex"),new byte[]{2}),"headset and controls put in");check(z.getEntry(QuestConverter.META)==null,"no account library where there was none");
     check(Arrays.equals(get.apply("assets/x/déjà.bin"),big)&&Arrays.equals(get.apply("lib/arm64-v8a/raw.so"),big)&&Arrays.equals(get.apply("META-INF/services/keep"),new byte[]{4})&&z.getEntry("META-INF/CERT.RSA")==null,"everything else kept");
     check(new String(get.apply(QuestConverter.SETTINGS)).equals("{\"walk\":\"arms\",\"hands\":false,\"room\":false,\"play\":\"camera\"}"),"how it's played");
     BinaryXml.Node r=BinaryXml.read(get.apply("AndroidManifest.xml")).root,app=r.all("application").get(0),act=app.all("activity").get(0);List<String> perms=new ArrayList<>();for(var p:r.all("uses-permission"))perms.add(p.text("name"));
     check(!perms.contains("android.permission.INTERNET")&&perms.contains("android.permission.RECORD_AUDIO")&&perms.contains("android.permission.VIBRATE"),"offline "+perms);
     check(r.all("uses-feature").size()==1&&app.all("uses-native-library").isEmpty(),"asks for no headset");
     check(act.attr(BinaryXml.ACCELERATED)==null&&act.attr(BinaryXml.ORIENTATION).data==6&&act.attr(BinaryXml.EXPORTED).data==-1,"its screen");
     int n=0;for(var c:act.all("intent-filter").get(0).all("category"))if("android.intent.category.LAUNCHER".equals(c.text("name")))n++;check(n==1,"one icon");
     check(app.all("provider").get(0).text("authorities").equals("com.example.apes.pocketkilnvr"),"started with the game");check(app.all("provider").size()==2&&app.all("provider").get(1).text("authorities").equals("com.example.apes.pocketrelic.gamelog"),"keeps its own log");
     check(ManifestPatcher.patch(get.apply("AndroidManifest.xml")).packageName.equals("com.example.apes"),"read by the other reader");
    }
   }
   files.put("lib/arm64-v8a/libovrplatformloader.so",new byte[]{1});apk(in,quest(true),files);check(QuestConverter.inspect(in.toFile(),34).metaAccount,"Meta's account library is noticed");
   QuestConverter.convert(in.toFile(),out.toFile(),new byte[]{7},new byte[]{8},new byte[]{6},new byte[]{5},"hands",true,false,null);try(ZipFile z=new ZipFile(out.toFile())){check(z.getInputStream(z.getEntry(QuestConverter.META)).read()==5,"and gives way");}
   QuestConverter.convert(in.toFile(),out.toFile(),new byte[]{7},new byte[]{8},new byte[]{6},new byte[]{5},"hands",true,false,true,null);
   try(ZipFile z=new ZipFile(out.toFile())){
    check(Arrays.equals(z.getInputStream(z.getEntry(QuestConverter.META)).readAllBytes(),files.get(QuestConverter.META)),"original Meta loader retained");
    check(new String(z.getInputStream(z.getEntry(QuestConverter.SETTINGS)).readAllBytes()).contains("\"originalMeta\":true"),"diagnostic mode recorded");
    for(var perm:BinaryXml.read(z.getInputStream(z.getEntry("AndroidManifest.xml")).readAllBytes()).root.all("uses-permission"))
     check(!"android.permission.INTERNET".equals(perm.text("name")),"original Meta test stays offline");
   }
   files.remove(QuestConverter.META);
   {BinaryXml x=BinaryXml.read(quest(true));x.root.children.add(named("uses-feature","oculus.software.handtracking").set("required",BinaryXml.REQUIRED,false));x.root.children.add(named("uses-permission","com.oculus.permission.HAND_TRACKING"));apk(in,x.write(),files);QuestConverter.Game g=QuestConverter.inspect(in.toFile(),34);check(g.knowsHands&&g.walk.equals("arms"),"may use bare hands");
    x.root.all("uses-feature").get(x.root.all("uses-feature").size()-1).set("required",BinaryXml.REQUIRED,true);apk(in,x.write(),files);g=QuestConverter.inspect(in.toFile(),34);check(g.knowsHands&&g.walk.equals("hands"),"bare hands only");
    x.root.children.add(named("uses-feature","com.oculus.feature.PASSTHROUGH"));apk(in,x.write(),files);QuestConverter.convert(in.toFile(),out.toFile(),new byte[]{7},new byte[]{8},new byte[]{6},new byte[]{5},"hands",true,false,null);
    try(ZipFile z=new ZipFile(out.toFile())){check(new String(z.getInputStream(z.getEntry(QuestConverter.SETTINGS)).readAllBytes()).contains("\"room\":true"),"shows the room");int cams=0;for(var p:BinaryXml.read(z.getInputStream(z.getEntry("AndroidManifest.xml")).readAllBytes()).root.all("uses-permission"))if("android.permission.CAMERA".equals(p.text("name")))cams++;check(cams==1,"so it may ask for the camera");}}
   {// its data beside it, drawn with Vulkan, and a headset plugin that wants one of Meta's
    Map<String,byte[]> more=new LinkedHashMap<>(files);more.put("assets/unity_obb_guid",new byte[]{1});more.put("classes2.dex","..getIsOnOculusHardware..".getBytes());
    BinaryXml x=BinaryXml.read(quest(true));x.root.children.add(named("uses-feature","android.hardware.vulkan.version").set("required",BinaryXml.REQUIRED,true));apk(in,x.write(),more);var g=QuestConverter.inspect(in.toFile(),34);check(g.files&&g.problem==null,"its data is elsewhere");
    QuestConverter.convert(in.toFile(),out.toFile(),new byte[]{7},new byte[]{8},new byte[]{6},new byte[]{5},"sticks",false,false,null);
    try(ZipFile z=new ZipFile(out.toFile())){String made=new String(z.getInputStream(z.getEntry(QuestConverter.SETTINGS)).readAllBytes());check(made.endsWith("\"vulkan\":true,\"device\":true,\"start\":\"com.example.Main\"}"),made);
     List<String> icons=new ArrayList<>();for(var act:BinaryXml.read(z.getInputStream(z.getEntry("AndroidManifest.xml")).readAllBytes()).root.all("application").get(0).all("activity"))for(var f:act.all("intent-filter"))for(var c:f.all("category"))if("android.intent.category.LAUNCHER".equals(c.text("name")))icons.add(act.text("name"));
     check(icons.equals(List.of("com.hcode91.pocketkiln.vr.VrFiles")),"the data comes first "+icons);}
    x.root.all("uses-feature").get(x.root.all("uses-feature").size()-1).set("required",BinaryXml.REQUIRED,false);apk(in,x.write(),files);QuestConverter.convert(in.toFile(),out.toFile(),new byte[]{7},new byte[]{8},new byte[]{6},new byte[]{5},"sticks",false,false,null);
    try(ZipFile z=new ZipFile(out.toFile())){check(new String(z.getInputStream(z.getEntry(QuestConverter.SETTINGS)).readAllBytes()).endsWith("\"play\":\"touch\"}"),"others are made as before");}}
   files.remove(QuestConverter.LOADER);files.put("lib/armeabi-v7a/libvrapi.so",new byte[]{1});files.remove("lib/arm64-v8a/raw.so");apk(in,quest(true),files);check(QuestConverter.inspect(in.toFile(),34).problem.contains("32-bit"),"32-bit");
   files.put("lib/arm64-v8a/libvrapi.so",new byte[]{1});apk(in,quest(true),files);check(QuestConverter.inspect(in.toFile(),34).problem.contains("before OpenXR"),"VrApi");
   apk(in,GeneralCompatibilityTest.manifest(false),Map.of("classes.dex",new byte[]{1}));check(QuestConverter.inspect(in.toFile(),34)==null,"an ordinary game isn't one");
   apk(in,new byte[]{1,2,3,4,5,6,7,8,9},Map.of());check(QuestConverter.inspect(in.toFile(),34)==null,"a damaged one isn't either");
   System.out.println("Quest games: recognised, converted, damaged and unsupported ones refused");
  }finally{Files.deleteIfExists(in);Files.deleteIfExists(out);Files.delete(d);}
 }
}
