#pragma once
// Only confirmed speech enters this cache. The field is an identity, never its value.
static NSString *const memoryPreference=@"VoiceMemory";
static NSString *const vocabularyPreference=@"VoiceVocabulary";
static NSMutableArray<NSDictionary *> *recentSpeech;
static NSTimer *memoryExpiry;
static NSDictionary *memoryOptions(void){
    return [NSUserDefaults.standardUserDefaults dictionaryForKey:memoryPreference]?:@{};
}
static void clearRecentSpeech(void){
    [memoryExpiry invalidate];memoryExpiry=nil;
    recentSpeech=nil;
}
static void expireSpeech(void){
    [memoryExpiry invalidate];memoryExpiry=nil;
    NSTimeInterval now=NSDate.timeIntervalSinceReferenceDate;
    while(recentSpeech.count){
        double age=now-[recentSpeech.firstObject[@"time"] doubleValue];
        if(age>=0 && age<600){
            memoryExpiry=[NSTimer scheduledTimerWithTimeInterval:600-age repeats:NO block:^(NSTimer *timer){expireSpeech();}];
            break;
        }
        [recentSpeech removeObjectAtIndex:0];
    }
}
static NSString *termKey(NSString *s){
    return [[s.lowercaseString componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] componentsJoinedByString:@""];
}
static BOOL validVoiceTerm(NSString *s){
    if(!s.length || s.length>48 || ![s isEqual:trimModelString(s)])return NO;
    return [s rangeOfString:@"^[\\p{L}\\p{M}\\p{N} .+#’'_-]+$" options:NSRegularExpressionSearch].location!=NSNotFound &&
           [s rangeOfCharacterFromSet:NSCharacterSet.letterCharacterSet].location!=NSNotFound;
}
static BOOL latinTermChar(unichar c){
    return (c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') || c=='_';
}
static NSArray *matchingVoiceTerms(NSArray *pairs,NSString *text){
    NSMutableArray *hits=[NSMutableArray array];
    // Keep boundaries between English words, also match "Touch Keys" to "TouchKeys".
    NSString *lower=text.lowercaseString;
    for(NSDictionary *pair in pairs){
        NSString *from=pair[@"from"],*to=pair[@"to"];
        if(!validVoiceTerm(from) || !validVoiceTerm(to))continue;
        BOOL match=NO;
        for(NSString *term in @[from,to]){
            NSString *key=termKey(term);
            if(!key.length)continue;
            NSMutableArray *parts=[NSMutableArray array];
            [key enumerateSubstringsInRange:NSMakeRange(0,key.length) options:NSStringEnumerationByComposedCharacterSequences
                usingBlock:^(NSString *s,NSRange r,NSRange enclosing,BOOL *stop){[parts addObject:[NSRegularExpression escapedPatternForString:s]];}];
            NSString *pattern=[NSString stringWithFormat:@"%@%@%@",
                latinTermChar([key characterAtIndex:0])?@"(?<![a-z0-9_])":@"",
                [parts componentsJoinedByString:@"\\s*"],
                latinTermChar([key characterAtIndex:key.length-1])?@"(?![a-z0-9_])":@""];
            if([lower rangeOfString:pattern options:NSRegularExpressionSearch].location!=NSNotFound){match=YES;break;}
        }
        if(match)[hits addObject:@{@"from":from,@"to":to}];
        if(hits.count==8)break;
    }
    return hits;
}
// A short change within one English word can be a spelling correction.
static NSDictionary *voiceReplacement(NSString *before,NSString *after){
    if(!before.length || !after.length || [before isEqual:after])return nil;
    NSUInteger left=[before commonPrefixWithString:after options:NSLiteralSearch].length;
    NSUInteger a=before.length,b=after.length;
    while(a>left && b>left && [before characterAtIndex:a-1]==[after characterAtIndex:b-1]){a--;b--;}
    if(a==left || b==left){
        NSString *change=a==left?[after substringWithRange:NSMakeRange(left,b-left)]:[before substringWithRange:NSMakeRange(left,a-left)];
        if(![termKey(before) isEqual:termKey(after)] &&
           (change.length>3 || [change rangeOfString:@"^[A-Za-z]+$" options:NSRegularExpressionSearch].location==NSNotFound ||
            !left || !latinTermChar([before characterAtIndex:left-1])))return nil;
    }
    while(left && latinTermChar([before characterAtIndex:left-1]) &&
          ((left<a && latinTermChar([before characterAtIndex:left])) || (left<b && latinTermChar([after characterAtIndex:left])) ||
           (left<a && [before characterAtIndex:left]==' ') || (left<b && [after characterAtIndex:left]==' ')))left--;
    while(a<before.length && latinTermChar([before characterAtIndex:a])){a++;b++;}
    if(a==left || b==left)return nil;
    if(a-left==1 && b-left==1 && left && [before characterAtIndex:left-1]>=0x4e00 && [before characterAtIndex:left-1]<=0x9fff)left--;
    NSString *from=trimModelString([before substringWithRange:NSMakeRange(left,a-left)]);
    NSString *to=trimModelString([after substringWithRange:NSMakeRange(left,b-left)]);
    if(!validVoiceTerm(from) || !validVoiceTerm(to) || [from isEqual:to] || from.length<2 || to.length<2)return nil;
    for(NSString *s in @[from,to]){
        if(s.length>28 || [s componentsSeparatedByString:@" "].count>3 ||
           [s rangeOfString:@"[0-9]{4}|\\p{Han}{7}" options:NSRegularExpressionSearch].location!=NSNotFound)return nil;
    }
    return @{@"from":from,@"to":to,@"learned":@YES};
}
static void rememberSpeech(pid_t pid,id field,NSString *result,NSString *before){
    NSDictionary *options=memoryOptions();
    if(!result.length || pid<=0)return;
    if(field && [options[@"context"] boolValue]){
        if(!recentSpeech)recentSpeech=[NSMutableArray array];
        NSUInteger start=result.length>240?result.length-240:0;
        start=[result rangeOfComposedCharacterSequenceAtIndex:start].location;
        [recentSpeech addObject:@{@"pid":@(pid),@"field":field,@"time":@(NSDate.timeIntervalSinceReferenceDate),
                                  @"text":[result substringFromIndex:start]}];
        NSUInteger matches=0;
        for(NSInteger i=recentSpeech.count-1;i>=0;i--){
            NSDictionary *entry=recentSpeech[i];
            if([entry[@"pid"] intValue]==pid && [field isEqual:entry[@"field"]] && ++matches>3)
                [recentSpeech removeObjectAtIndex:i];
        }
        if(recentSpeech.count>24)[recentSpeech removeObjectAtIndex:0];
        expireSpeech();
    }
    if(![options[@"terms"] boolValue] || ![options[@"learn"] boolValue])return;
    NSDictionary *pair=voiceReplacement(before,result);
    if(!pair)return;
    NSUserDefaults *store=NSUserDefaults.standardUserDefaults;
    NSMutableArray *pairs=[[store arrayForKey:vocabularyPreference] mutableCopy]?:[NSMutableArray array];
    for(NSDictionary *existing in [pairs copy]){
        if(![termKey(existing[@"from"]) isEqual:termKey(pair[@"from"])])continue;
        if(![existing[@"learned"] boolValue])return;
        [pairs removeObject:existing];
    }
    if(pairs.count>=256){
        NSDictionary *oldest=nil;
        for(NSDictionary *item in pairs.reverseObjectEnumerator)if([item[@"learned"] boolValue]){oldest=item;break;}
        if(!oldest)return;
        [pairs removeObject:oldest];
    }
    [pairs insertObject:pair atIndex:0];
    [store setObject:pairs forKey:vocabularyPreference];
}
static NSDictionary *voiceReferences(pid_t pid,id field,NSString *text){
    NSDictionary *options=memoryOptions();
    NSMutableDictionary *refs=[NSMutableDictionary dictionary];
    if(field && [options[@"context"] boolValue]){
        expireSpeech();
        NSMutableArray *history=[NSMutableArray array];
        for(NSDictionary *entry in recentSpeech)
            if([entry[@"pid"] intValue]==pid && [field isEqual:entry[@"field"]])[history addObject:entry[@"text"]];
        if(history.count)refs[@"history"]=history;
    }
    if([options[@"terms"] boolValue]){
        NSArray *terms=matchingVoiceTerms([NSUserDefaults.standardUserDefaults arrayForKey:vocabularyPreference],text);
        if(terms.count)refs[@"terms"]=terms;
    }
    return refs;
}
