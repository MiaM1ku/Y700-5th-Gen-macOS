#pragma once
#import <Foundation/Foundation.h>
#include <sherpa-onnx/c-api/c-api.h>
#include <math.h>
// One recognizer, used exclusively by the speech queue.
static const SherpaOnnxOfflineRecognizer *jkRecognizer;
static void jkUnloadRecognizer(void){
    if(jkRecognizer)SherpaOnnxDestroyOfflineRecognizer(jkRecognizer);
    jkRecognizer=NULL;
}
static BOOL jkLoadRecognizer(NSString *folder){
    if(jkRecognizer)return YES;
    NSString *model=[folder stringByAppendingPathComponent:@"model.int8.onnx"];
    NSString *tokens=[folder stringByAppendingPathComponent:@"tokens.txt"];
    if(![NSFileManager.defaultManager isReadableFileAtPath:model] ||
       ![NSFileManager.defaultManager isReadableFileAtPath:tokens])return NO;
    SherpaOnnxOfflineRecognizerConfig config={0};
    config.feat_config.sample_rate=16000;
    config.feat_config.feature_dim=80;
    config.model_config.tokens=tokens.fileSystemRepresentation;
    config.model_config.sense_voice.model=model.fileSystemRepresentation;
    config.model_config.sense_voice.language="auto";
    config.model_config.sense_voice.use_itn=1;
    config.model_config.provider="cpu";
    config.model_config.num_threads=3;
    config.decoding_method="greedy_search";
    jkRecognizer=SherpaOnnxCreateOfflineRecognizer(&config);
    return jkRecognizer!=NULL;
}
static NSString *jkTranscribe(NSString *folder,const float *audio,int count,int rate){
    if(!audio || rate<8000 || count<rate/4)return @"";
    int first=0,last=count;
    while(first<last && fabsf(audio[first])<0.0001f)first++;
    while(last>first && fabsf(audio[last-1])<0.0001f)last--;
    if(first==last)return @"";
    if(first>rate)audio+=first;
    else first=0;
    count=(count-last>rate ? last : count)-first;
    if(count<rate/4)return @"";
    double energy=0;
    for(int i=0;i<count;i++)energy+=audio[i]*audio[i];
    if(energy/count<1.e-7)return @"";
    if(!jkLoadRecognizer(folder))return nil;
    const SherpaOnnxOfflineStream *stream=SherpaOnnxCreateOfflineStream(jkRecognizer);
    if(!stream)return nil;
    SherpaOnnxAcceptWaveformOffline(stream,rate,audio,count);
    SherpaOnnxDecodeOfflineStream(jkRecognizer,stream);
    const SherpaOnnxOfflineRecognizerResult *result=SherpaOnnxGetOfflineStreamResult(stream);
    NSString *s=result && result->text?[NSString stringWithUTF8String:result->text]:nil;
    if(result)SherpaOnnxDestroyOfflineRecognizerResult(result);
    SherpaOnnxDestroyOfflineStream(stream);
    s=[[s componentsSeparatedByCharactersInSet:NSCharacterSet.controlCharacterSet] componentsJoinedByString:@""];
    return [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
}
