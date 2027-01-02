#pragma once
#import <AVFoundation/AVFoundation.h>
#import "Recognize.h"
#import "ModelSettings.h"
typedef enum {JKIdle,JKPermission,JKStarting,JKListening,JKDecoding,JKReview,JKFailure,JKDenied} JKSpeech;
static JKSpeech speech;
static NSString *speechText;
static AVAudioEngine *recorder;
#import "VoiceInput.h"
static NSMutableData *samples;
static NSTimer *tick;
static int rate;
static NSUInteger turn;
static pid_t target;
static id speechField, memoryField;
static NSString *editBaseline,*editedVersion;
static NSRange selection;
static CGFloat scrollX;
static NSUInteger editTicket;
static NSMutableString *transcript;
static NSString *partialText;
static BOOL previewPending;
static int elapsedSeconds;
static CGFloat bubbleOffset;
static BOOL editingBubble, choosingKeyboard, bubbleCursor;
static NSString *originalSpeech;
static void revealBubble(NSUInteger pos);
static NSUInteger bubbleVerticalIndex(NSUInteger pos,BOOL down);
static dispatch_queue_t speechQueue;
static NSUInteger voiceGeneration;
static void disableSpeech(void){
    juniorCancelVoice();
    clearRecentSpeech();
    preparedInput=nil;
    __atomic_add_fetch(&voiceGeneration,1,__ATOMIC_RELEASE);
    if(speechQueue)dispatch_async(speechQueue,^{jkUnloadRecognizer();});
}
extern BOOL juniorInsertTrialVoice(NSString *text);
static NSProgress *correction;
static NSString *alternateDraft,*correctionLabel;
static void stopCorrection(void){
    [correction cancel];
    correction=nil;
    alternateDraft=nil;
    correctionLabel=nil;
}
static void startDraftEdit(void){
    if(!gMode.voiceOnly || correction)stopCorrection();
}
#import "Draft.h"
static BOOL sameTarget(void){
    if(gSecret || gSystem.secret() || !gShown || NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier!=target)return NO;
    if(!speechField)return YES;
    AXUIElementRef app=AXUIElementCreateApplication(target);
    AXUIElementSetMessagingTimeout(app,0.10);
    CFTypeRef current=NULL;
    AXUIElementCopyAttributeValue(app,kAXFocusedUIElementAttribute,&current);
    CFRelease(app);
    return [speechField isEqual:CFBridgingRelease(current)];
}
static void speechSet(JKSpeech next,NSString *text){
    stopCorrection();
    editBaseline=editedVersion=nil;
    if(next==JKIdle || next==JKReview || next==JKFailure)partialText=nil;
    bubbleOffset=0;
    choosingKeyboard=NO;
    bubbleCursor=NO;
    originalSpeech=next==JKReview?[text copy]:nil;
    BOOL collapse=editingBubble && next!=JKReview;
    if(collapse)editingBubble=NO;
    BOOL reviewChanged=(speech==JKReview)!=(next==JKReview);
    speech=next;
    speechText=text;
    selection=NSMakeRange(text.length,0);
    scrollX=0;
    __atomic_store_n(&editTicket,next==JKReview ? ++turn : 0,__ATOMIC_RELEASE);
    if(next==JKReview)revealDraft(selection.location);
    if(collapse || (reviewChanged && gFollowInput && gChinese && !gNine))refresh();
    gView.needsDisplay=YES;
}
static void reviewTranscript(NSString *original){
    speechSet(JKReview,original);
    NSMutableDictionary *cfg=[[NSUserDefaults.standardUserDefaults dictionaryForKey:modelPreference] mutableCopy];
    if(![cfg[@"enabled"] boolValue] || ![cfg[@"localKey"] boolValue])return;
    cfg[@"references"]=voiceReferences(target,memoryField,original);
    NSUInteger ticket=turn;
    correctionLabel=@"纠错中";
    revealDraft(selection.location);
    correction=requestCorrection(cfg,nil,original,^(NSString *answer,NSString *error){
        (void)error;
        if(ticket!=turn || speech!=JKReview || !correction)return;
        if(!sameTarget()){juniorCancelVoice();return;}
        correction=nil;
        bubbleOffset=0;
        if(gReading || gPinyin.busy){stopCorrection();gView.needsDisplay=YES;return;}
        if(!answer.length || [answer isEqual:original]){
            correctionLabel=answer.length?@"已校对":@"用原文";
            if(answer.length && gMode.voiceOnly)alternateDraft=original;
        }else{
            alternateDraft=original;
            speechText=answer;
            correctionLabel=@"看原文";
            selection=NSMakeRange(answer.length,0);
        }
        revealDraft(selection.location);
    });
}
static void switchDraft(void){
    bubbleOffset=0;
    bubbleCursor=NO;
    if(alternateDraft){
        NSString *previous=speechText;
        speechText=alternateDraft;
        alternateDraft=previous;
        correctionLabel=[correctionLabel isEqual:@"看改稿"]?@"看原文":@"看改稿";
        selection=NSMakeRange(speechText.length,0);
    }else stopCorrection();
    revealDraft(selection.location);
}
static void commitVoiceText(NSString *result){
    if(speech!=JKReview || !result.length || gReading || gPinyin.busy || !sameTarget()){NSBeep();return;}
    BOOL trial=target==getpid();
    if(trial){
        if(!juniorInsertTrialVoice(result)){NSBeep();return;}
    }else if(NSApp.active || !juniorCanPost()){NSBeep();return;}
    if([[NSUserDefaults.standardUserDefaults dictionaryForKey:modelPreference][@"enabled"] boolValue])
        rememberSpeech(target,memoryField,result,[editedVersion isEqual:result]?editBaseline:nil);
    juniorCancelVoice();
    if(!trial)sendText(result);
}
static void commitVoice(void){commitVoiceText(speechText);}
static void stopAudio(void){
    [tick invalidate];tick=nil;
    if(recorder){
        [recorder stop];
        drainFrames(&jkInput,samples);
        memset_s(&jkInput,sizeof jkInput,0,sizeof jkInput);
        recorder=nil;
        warmInput();
    }
}
void juniorCancelVoice(void){
    if(!speech)return;
    turn++;
    if(speech==JKReview && (gReading || gPinyin.busy))[gPinyin forget];
    stopAudio();
    samples=nil;
    transcript=nil;
    speechField=memoryField=nil;
    speechSet(JKIdle,nil);
}
// A preview never consumes audio or enters the correction request. Only one
// snapshot can queue ahead of the final decode, even on a slow device.
static void previewAudio(void){
    if(previewPending || !samples.length || !gMode.voiceOnly || speech!=JKListening)return;
    NSString *modelDir=baldurVoiceModelFolder();
    if(!modelDir)return;
    previewPending=YES;
    NSUInteger ticket=turn;
    int hz=rate;
    NSData *snapshot=[samples copy];
    if(!speechQueue)speechQueue=dispatch_queue_create("org.baldur.osk.speech",DISPATCH_QUEUE_SERIAL);
    dispatch_async(speechQueue,^{@autoreleasepool{
        NSString *s=jkTranscribe(modelDir,snapshot.bytes,(int)(snapshot.length/sizeof(float)),hz);
        dispatch_async(dispatch_get_main_queue(),^{
            previewPending=NO;
            if(turn!=ticket || speech!=JKListening || !gMode.voiceOnly || !s.length)return;
            if(!sameTarget()){juniorCancelVoice();return;}
            partialText=[transcript stringByAppendingString:s];
            gView.needsDisplay=YES;
        });
    }});
}
static void decodeChunk(BOOL last){
    NSData *audio;
    @synchronized(samples){
        NSUInteger n=samples.length;
        if(!last){
            // Split at a quiet 40 ms interval near the end of each chunk.
            const float *pcm=samples.bytes;
            int step=rate/25, end=(int)(n/sizeof(float)), split=end;
            double best=INFINITY;
            for(int i=MAX(0,end-3*rate);i+step<end;i+=step){
                double power=0;
                for(int j=i;j<i+step;j++)power+=pcm[j]*pcm[j];
                if(power<best){best=power;split=i+step/2;}
            }
            n=split*sizeof(float);
        }
        audio=[samples subdataWithRange:NSMakeRange(0,n)];
        [samples replaceBytesInRange:NSMakeRange(0,n) withBytes:NULL length:0];
    }
    if(last){samples=nil;speechSet(JKDecoding,@"正在识别…");}
    const int hz=rate;
    const NSUInteger ticket=turn;
    const NSUInteger generation=__atomic_load_n(&voiceGeneration,__ATOMIC_ACQUIRE);
    if(!speechQueue)speechQueue=dispatch_queue_create("org.baldur.osk.speech",DISPATCH_QUEUE_SERIAL);
    NSString *modelDir=baldurVoiceModelFolder();
    dispatch_async(speechQueue,^{@autoreleasepool{
        if(generation!=__atomic_load_n(&voiceGeneration,__ATOMIC_ACQUIRE))return;
        NSString *s=modelDir ? jkTranscribe(modelDir,audio.bytes,(int)(audio.length/sizeof(float)),hz) : nil;
        dispatch_async(dispatch_get_main_queue(),^{
            if(turn!=ticket)return;
            if(!sameTarget()){juniorCancelVoice();return;}
            if(!s){stopAudio();samples=nil;turn++;speechSet(JKFailure,@"语音模型加载失败");return;}
            [transcript appendString:s];
            if(!last){
                if(gMode.voiceOnly){partialText=[transcript copy];gView.needsDisplay=YES;}
                return;
            }
            if(transcript.length)reviewTranscript([transcript copy]);
            else {
                speechSet(JKFailure,@"没听清，请重试");
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW,3*NSEC_PER_SEC),dispatch_get_main_queue(),^{
                    if(turn==ticket && speech==JKFailure)juniorCancelVoice();
                });
            }
            transcript=nil;
        });
    }});
}
static void finishAudio(void){
    if(speech!=JKListening && !(speech==JKStarting && recorder))return;
    BOOL lost=__atomic_load_n(&jkInput.overflow,__ATOMIC_ACQUIRE);
    stopAudio();
    if(!sameTarget()){juniorCancelVoice();return;}
    if(lost){juniorCancelVoice();speechSet(JKFailure,@"录音中断，请重试");return;}
    decodeChunk(YES);
}
static BOOL launchInput(void){
    prepareInput();
    if(!preparedInput)return NO;
    recorder=preparedInput;
    preparedInput=nil;
    rate=preparedRate;
    @try {
        if([recorder startAndReturnError:NULL])return YES;
    } @catch(NSException *exception){}
    stopAudio();
    return NO;
}
static void startAudio(void){
    if(!voiceActive() || gSecret || gSystem.secret() || !gShown ||
       NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier!=target){juniorCancelVoice();return;}
    BOOL cached=preparedInput!=nil;
    if(!launchInput() && !(cached && launchInput())){
        speechSet(JKFailure,@"麦克风启动失败");return;
    }
    transcript=[NSMutableString string];
    if(!speechQueue)speechQueue=dispatch_queue_create("org.baldur.osk.speech",DISPATCH_QUEUE_SERIAL);
    NSString *modelDir=baldurVoiceModelFolder();
    if(modelDir)dispatch_async(speechQueue,^{jkLoadRecognizer(modelDir);});
    samples=[NSMutableData dataWithCapacity:21*rate*sizeof(float)];
    speechSet(JKStarting,@"正在启动麦克风…");
    NSTimeInterval start=NSProcessInfo.processInfo.systemUptime;
    elapsedSeconds=0;
    __block NSTimeInterval nextPreview=start+1.2;
    __block NSTimeInterval nextCheck=start+0.25;
    tick=[NSTimer timerWithTimeInterval:0.01 repeats:YES block:^(NSTimer *timer){
        (void)timer;
        NSTimeInterval now=NSProcessInfo.processInfo.systemUptime;
        if(drainFrames(&jkInput,samples) && speech==JKStarting){
            speechSet(JKListening,@"录音中");
        }
        if(now<nextCheck)return;
        nextCheck=now+0.25;
        if(speech==JKStarting && now-start>2.0){
            juniorCancelVoice();speechSet(JKFailure,@"没有收到音频，请重试");return;
        }
        if(!sameTarget()){juniorCancelVoice();return;}
        if(gContact[kMouse].role==RoleVoice && !(NSEvent.pressedMouseButtons&3)){
            gContact[kMouse].role=RoleNone;
            finishAudio();
            return;
        }
        if(!recorder.running || __atomic_load_n(&jkInput.overflow,__ATOMIC_ACQUIRE)){finishAudio();return;}
        if(samples.length>=20*rate*sizeof(float)){
            decodeChunk(NO);
            nextPreview=now+1.2;
        }
        if(gMode.voiceOnly){
            if(elapsedSeconds!=(int)(now-start)){elapsedSeconds=(int)(now-start);gView.needsDisplay=YES;}
            if(now>=nextPreview){previewAudio();nextPreview=now+1.6;}
        }
    }];
    [NSRunLoop.mainRunLoop addTimer:tick forMode:NSRunLoopCommonModes];
}
static void beginVoice(void){
    if(modelSettings.window.isKeyWindow)return;
    if(!voiceActive() || gSecret || gSystem.secret() || !gShown || speech || gReading || gPinyin.busy || osk_mods(gMods))return;
    NSRunningApplication *front=NSWorkspace.sharedWorkspace.frontmostApplication;
    target=front.processIdentifier;
    if(target<=0 || [front.bundleIdentifier isEqual:@"com.apple.loginwindow"])return;
    speechSet(JKStarting,@"正在启动麦克风…");
    memoryField=target==getpid() && juniorTrialFocused()?@"trial":nil;
    if(AXIsProcessTrusted() && target!=getpid()){
        AXUIElementRef app=AXUIElementCreateApplication(target);
        AXUIElementSetMessagingTimeout(app,0.10);
        CFTypeRef current=NULL,sub=NULL;
        AXUIElementCopyAttributeValue(app,kAXFocusedUIElementAttribute,&current);
        CFRelease(app);
        if(current)AXUIElementCopyAttributeValue((AXUIElementRef)current,kAXSubroleAttribute,&sub);
        NSString *role=CFBridgingRelease(sub);
        speechField=CFBridgingRelease(current);
        if([role isEqual:@"AXSecureTextField"] || [role isEqual:@"AXPasscodeBox"]){juniorCancelVoice();return;}
        if(speechField){
            CFTypeRef kind=NULL;
            AXUIElementCopyAttributeValue((__bridge AXUIElementRef)speechField,kAXRoleAttribute,&kind);
            NSString *name=CFBridgingRelease(kind);
            if([@[@"AXTextField",@"AXTextArea",@"AXComboBox",@"AXSearchField"] containsObject:name])
                memoryField=speechField;
        }
    }
    NSUInteger ticket=++turn;
    AVAuthorizationStatus auth=[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if(auth==AVAuthorizationStatusAuthorized){startAudio();return;}
    if(auth!=AVAuthorizationStatusNotDetermined){speechSet(JKDenied,@"麦克风未授权，点此设置");return;}
    speechSet(JKPermission,@"等待麦克风授权");
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL allowed){
        dispatch_async(dispatch_get_main_queue(),^{
            if(turn!=ticket)return;
            if(allowed && sameTarget())startAudio();
            else if(allowed)juniorCancelVoice();
            else speechSet(JKDenied,@"麦克风未授权，点此设置");
        });
    }];
}
