#pragma once
// Same geometry for drawing, pointer events and the direct touch channel.
static NSRect speechButton(void){
    return NSMakeRect(22,OskSpeechHeight-126,gBoard.width-174,88);
}
static BOOL hitsSpeechButton(double x,double y){
    return [[NSBezierPath bezierPathWithRoundedRect:speechButton() xRadius:44 yRadius:44] containsPoint:NSMakePoint(x,y)];
}
typedef enum { BubbleNone, BubbleBody, BubbleVersion, BubbleCommit, BubbleSwitch,
               BubbleCopy, BubblePaste, BubbleLeft, BubbleDown, BubbleUp, BubbleRight,
               BubbleDelete, BubbleClose, BubbleReturn,
               BubbleNine, BubbleFull, BubbleSolo, BubbleCancel, BubbleSelection } BubbleAction;
static const OskKey bubbleKeys[]={
    [BubbleCopy]={.kind=OskCopy,.code=0x08}, [BubblePaste]={.kind=OskPaste,.code=0x09},
    [BubbleLeft]={.kind=OskArrow,.code=0x7b}, [BubbleDown]={.kind=OskArrow,.code=0x7d},
    [BubbleUp]={.kind=OskArrow,.code=0x7e}, [BubbleRight]={.kind=OskArrow,.code=0x7c},
    [BubbleDelete]={.kind=OskDelete,.code=0x33}, [BubbleReturn]={.kind=OskReturn,.code=0x24}
};
static BOOL bubbleKeysEnabled(void){
    return (speech==JKIdle || speech==JKReview) && !gSecret && !gReading && !gPinyin.busy;
}
static NSRect bubbleRect(void){
    return NSMakeRect(16,gMode.voiceEditing?14:70,gBoard.width-32,gMode.voiceEditing?142:248);
}
static NSRect bubbleBody(void){
    NSRect r=bubbleRect();
    return NSMakeRect(34,NSMinY(r)+62,r.size.width-36,r.size.height-76);
}
static NSRect bubbleControl(BubbleAction action){
    if(action>=BubbleSwitch && action<=BubbleClose)
        return NSMakeRect(16+55*(action-BubbleSwitch),10,48,48);
    CGFloat top=NSMinY(bubbleRect())+8;
    switch(action){
        case BubbleBody:return bubbleBody();
        case BubbleVersion:return NSMakeRect(gBoard.width-194,top,84,42);
        case BubbleCommit:return NSMakeRect(gBoard.width-102,top,74,42);
        case BubbleReturn:return NSMakeRect(gBoard.width-132,NSMinY(speechButton()),110,88);
        case BubbleNine:case BubbleFull:case BubbleSolo:{
            BOOL solo=gMode.voiceOnly && !gMode.voiceEditing;
            CGFloat x=solo?20:gBoard.width-228;
            CGFloat y=solo?68:OskBar+4+(gMode.voiceEditing?OskEditorTop:0);
            return NSMakeRect(x,y+54*(action-BubbleNine),208,54);
        }
        default:return NSZeroRect;
    }
}
static BubbleAction bubbleAt(double x,double y){
    NSPoint p=NSMakePoint(x,y);
    if(gMode.voiceOnly && !gMode.voiceEditing && NSPointInRect(p,bubbleControl(BubbleClose)))return BubbleClose;
    if(choosingKeyboard){
        for(int i=BubbleNine;i<=BubbleSolo;i++)
            if(NSPointInRect(p,bubbleControl(i)))return i;
        return BubbleCancel;
    }
    if(!gMode.voiceOnly)return BubbleNone;
    if(!gMode.voiceEditing){
        if(NSPointInRect(p,bubbleControl(BubbleSwitch)))return BubbleSwitch;
        if(bubbleKeysEnabled()){
            for(int i=BubbleCopy;i<=BubbleDelete;i++)
                if(NSPointInRect(p,bubbleControl(i)))return i;
            if(NSPointInRect(p,bubbleControl(BubbleReturn)))return BubbleReturn;
        }
    }
    if(speech!=JKReview)return BubbleNone;
    if(alternateDraft && NSPointInRect(p,bubbleControl(BubbleVersion)))return BubbleVersion;
    if(NSPointInRect(p,bubbleControl(BubbleCommit)))return BubbleCommit;
    if(NSPointInRect(p,bubbleBody()))return BubbleBody;
    return BubbleNone;
}
// TextKit measures and draws the same glyphs used for hit testing. No text
// view becomes first responder, so the destination keeps keyboard focus.
static NSTextStorage *bubbleLayout(NSString *s,NSColor *color){
    NSMutableParagraphStyle *style=[NSMutableParagraphStyle new];
    style.lineSpacing=3;
    NSTextStorage *storage=[[NSTextStorage alloc] initWithString:s ?: @"" attributes:@{
        NSFontAttributeName:[NSFont systemFontOfSize:20], NSForegroundColorAttributeName:color,
        NSParagraphStyleAttributeName:style}];
    NSLayoutManager *layout=[NSLayoutManager new];
    NSTextContainer *box=[[NSTextContainer alloc] initWithSize:NSMakeSize(NSWidth(bubbleBody()),CGFLOAT_MAX)];
    box.lineFragmentPadding=0;
    [storage addLayoutManager:layout];
    [layout addTextContainer:box];
    [layout ensureLayoutForTextContainer:box];
    return storage;
}
static CGFloat bubbleRange(NSLayoutManager *layout){
    return MAX(0,ceil(NSMaxY([layout usedRectForTextContainer:layout.textContainers.firstObject]))-NSHeight(bubbleBody())+3);
}
static void scrollBubble(CGFloat dy){
    NSTextStorage *storage=bubbleLayout(speechText,ink());
    bubbleOffset=MIN(bubbleRange(storage.layoutManagers.firstObject),MAX(0,bubbleOffset+dy));
    gView.needsDisplay=YES;
}
static NSUInteger bubbleCharacter(NSLayoutManager *layout,NSPoint point){
    CGFloat fraction=0;
    NSUInteger i=[layout characterIndexForPoint:point inTextContainer:layout.textContainers.firstObject fractionOfDistanceBetweenInsertionPoints:&fraction];
    if(i>=speechText.length)return speechText.length;
    NSRange r=[speechText rangeOfComposedCharacterSequenceAtIndex:i];
    return fraction>=0.5?NSMaxRange(r):r.location;
}
static NSUInteger bubbleIndex(double x,double y){
    NSTextStorage *storage=bubbleLayout(speechText,ink());
    NSPoint point=NSMakePoint(x-NSMinX(bubbleBody()),y-NSMinY(bubbleBody())+bubbleOffset);
    return bubbleCharacter(storage.layoutManagers.firstObject,point);
}
static NSRect bubbleCaret(NSLayoutManager *layout,NSUInteger pos){
    if(!speechText.length)return NSMakeRect(0,0,2,24);
    BOOL end=pos>=speechText.length;
    NSUInteger index=[layout glyphIndexForCharacterAtIndex:end?speechText.length-1:pos];
    NSRect r=[layout boundingRectForGlyphRange:NSMakeRange(index,1) inTextContainer:layout.textContainers.firstObject];
    return NSMakeRect(end?NSMaxX(r):NSMinX(r),NSMinY(r),2,24);
}
static NSUInteger bubbleVerticalIndex(NSUInteger pos,BOOL down){
    if(!speechText.length)return 0;
    NSTextStorage *storage=bubbleLayout(speechText,ink());
    NSLayoutManager *layout=storage.layoutManagers.firstObject;
    NSUInteger glyph=[layout glyphIndexForCharacterAtIndex:MIN(pos,speechText.length-1)];
    NSRange line;
    [layout lineFragmentRectForGlyphAtIndex:glyph effectiveRange:&line];
    if(down && NSMaxRange(line)>=layout.numberOfGlyphs)return speechText.length;
    if(!down && !line.location)return 0;
    NSUInteger next=down?NSMaxRange(line):line.location-1;
    NSRect row=[layout lineFragmentRectForGlyphAtIndex:next effectiveRange:&line];
    CGFloat x=NSMinX(bubbleCaret(layout,pos));
    NSUInteger i=bubbleCharacter(layout,NSMakePoint(x,NSMidY(row)));
    if(NSMaxRange(line)<layout.numberOfGlyphs)
        i=MIN(i,[layout characterIndexForGlyphAtIndex:NSMaxRange(line)-1]);
    return i;
}
static void revealBubble(NSUInteger pos){
    NSTextStorage *storage=bubbleLayout(speechText,ink());
    NSLayoutManager *layout=storage.layoutManagers.firstObject;
    NSRect caret=bubbleCaret(layout,pos);
    bubbleOffset=MIN(bubbleOffset,NSMinY(caret));
    bubbleOffset=MAX(bubbleOffset,NSMaxY(caret)-NSHeight(bubbleBody()));
    bubbleOffset=MAX(0,MIN(bubbleOffset,bubbleRange(layout)));
}
static void drawSpeechBubble(void){
    NSRect r=bubbleRect(),body=bubbleBody();
    NSColor *base=shade(0xffffff,0x343437),*tint=shade(0x075ebc,0x99cdff);
    fill(r,19,base);
    if(!gMode.voiceEditing){
        NSBezierPath *tail=[NSBezierPath bezierPath];
        CGFloat x=NSMidX(speechButton()),y=NSMaxY(r);
        [tail moveToPoint:NSMakePoint(x-16,y-1)];
        [tail lineToPoint:NSMakePoint(x,y+12)];
        [tail lineToPoint:NSMakePoint(x+16,y-1)];
        [tail closePath];[base setFill];[tail fill];
    }
    BOOL review=speech==JKReview,raw=[correctionLabel isEqual:@"看改稿"];
    NSString *title=@"语音预览";
    if(review){
        if(correction)title=@"校正中…";
        else if(raw)title=@"原文";
        else if([correctionLabel isEqual:@"已校对"])title=@"已校对";
        else if(alternateDraft)title=@"校正稿";
        else if([correctionLabel isEqual:@"用原文"])title=@"校正失败 · 原文";
        if(alternateDraft){
            NSRect v=bubbleControl(BubbleVersion);
            fill(v,12,shade(0xeaf2ff,0x233f5e));
            text(raw?@"改稿":@"原文",17,tint,NSMidX(v),NSMidY(v),0);
        }
        NSRect c=bubbleControl(BubbleCommit);
        fill(c,12,shade(0x0967d8,0x1268d2));
        text(gMode.voiceEditing?@"完成":@"填入",17,NSColor.whiteColor,NSMidX(c),NSMidY(c),0);
    }
    symbol(gMode.voiceEditing?@"pencil":review?@"text.bubble":@"waveform",18,tint,44,NSMinY(r)+29);
    [title drawAtPoint:NSMakePoint(63,NSMinY(r)+18) withAttributes:look(16,tint,0)];
    fill(NSMakeRect(NSMinX(body),NSMinY(body)-9,NSWidth(body),1),0,shade(0xe7ebf1,0x48484e));
    NSString *s=review?speechText:partialText;
    if(!review && !s.length)s=speechText ?: @"等待录音";
    NSTextStorage *storage=bubbleLayout(s,review || partialText?shade(0x172132,0xf5f7fc):shade(0x626c7c,0xbfc4cc));
    NSLayoutManager *layout=storage.layoutManagers.firstObject;
    CGFloat range=bubbleRange(layout);
    CGFloat offset=review?MIN(range,bubbleOffset):range;
    clip((OskRect){body.origin.x,body.origin.y,body.size.width,body.size.height},0,^{
        NSPoint origin=NSMakePoint(NSMinX(body),NSMinY(body)-offset);
        if(review && (gMode.voiceEditing || bubbleCursor)){
            if(selection.length){
                NSRange glyphs=[layout glyphRangeForCharacterRange:selection actualCharacterRange:NULL];
                [layout enumerateEnclosingRectsForGlyphRange:glyphs withinSelectedGlyphRange:NSMakeRange(NSNotFound,0)
                    inTextContainer:layout.textContainers.firstObject usingBlock:^(NSRect selected,BOOL *stop){
                    fill(NSOffsetRect(selected,origin.x,origin.y),2,[tint colorWithAlphaComponent:0.23]);
                }];
            }else{
                NSRect caret=bubbleCaret(layout,selection.location);
                caret.origin.x=MIN(caret.origin.x,NSWidth(body)-2);
                fill(NSOffsetRect(caret,origin.x,origin.y),1,tint);
            }
        }
        [layout drawGlyphsForGlyphRange:NSMakeRange(0,layout.numberOfGlyphs) atPoint:origin];
    });
    if(range>0){
        CGFloat h=MAX(14,body.size.height*body.size.height/(body.size.height+range));
        fill(NSMakeRect(NSMaxX(r)-9,NSMinY(body)+(body.size.height-h)*offset/range,3,h),1.5,[tint colorWithAlphaComponent:0.48]);
    }
}
static void drawKeyboardChooser(void){
    NSRect menu=NSInsetRect(NSUnionRect(bubbleControl(BubbleNine),bubbleControl(BubbleSolo)),-5,-5);
    fill(NSInsetRect(menu,-1,-1),17,shade(0xc9cfd9,0x61616a));
    fill(menu,16,shade(0xf6f8fc,0x333337));
    BubbleAction current=gMode.voiceOnly && !gMode.voiceEditing?BubbleSolo:gMode.nine?BubbleNine:BubbleFull;
    for(int i=BubbleNine;i<=BubbleSolo;i++){
        NSRect b=bubbleControl(i);
        BOOL selected=i==current;
        NSColor *color=selected?shade(0x075ebc,0x99cdff):ink();
        if(selected){
            fill(b,12,shade(0xe1edff,0x233f5e));
            symbol(@"checkmark",16,color,NSMaxX(b)-22,NSMidY(b));
        }
        NSString *name=i==BubbleNine?@"九宫格拼音":i==BubbleFull?@"26 键全键盘":@"单键语音";
        symbol(i==BubbleNine?@"square.grid.3x3":i==BubbleFull?@"keyboard":@"mic.fill",18,color,NSMinX(b)+26,NSMidY(b));
        [name drawAtPoint:NSMakePoint(NSMinX(b)+52,NSMidY(b)-12) withAttributes:look(17,color,0)];
    }
}
static void drawVoiceOnly(void){
    fill(NSMakeRect(0,0,gBoard.width,gBoard.height),20,shade(0xeff1f6,0x202023));
    drawSpeechBubble();
    if(gMode.voiceEditing)return;
    BOOL enabled=bubbleKeysEnabled();
    NSColor *keyFace=shade(0xffffff,0x38383c);
    for(int i=BubbleSwitch;i<=BubbleClose;i++){
        NSRect b=bubbleControl(i);
        BOOL active=i==BubbleSwitch && choosingKeyboard;
        fill(b,12,active?shade(0x0967d8,0x1268d2):keyFace);
        NSString *name=i==BubbleSwitch?@"keyboard":i==BubbleClose?@"xmark":symbolOf(&bubbleKeys[i]);
        NSColor *fg=active?NSColor.whiteColor:i==BubbleClose || enabled?ink():faint();
        symbol(name,19,fg,NSMidX(b),NSMidY(b));
    }
    NSRect enter=bubbleControl(BubbleReturn);
    fill(enter,26,keyFace);
    symbol(symbolOf(&bubbleKeys[BubbleReturn]),29,enabled?ink():faint(),NSMidX(enter),NSMidY(enter));
    NSRect r=speechButton();
    BOOL live=speech==JKListening,waiting=speech==JKStarting || speech==JKPermission || speech==JKDecoding;
    NSColor *color=live?shade(0xd82e40,0xcf273a):waiting?shade(0x63738b,0x505c72):shade(0x0766dc,0x0869de);
    fill(NSInsetRect(r,-6,-6),50,[color colorWithAlphaComponent:0.12]);
    fill(r,44,color);
    NSString *label=@"按住说话",*icon=@"mic.fill";
    if(live){
        label=[NSString stringWithFormat:@"录音中  %02d:%02d",elapsedSeconds/60,elapsedSeconds%60];
        icon=@"waveform";
    }else if(waiting){label=speech==JKDecoding?@"识别中":speech==JKPermission?@"等待授权":@"启动中";icon=@"ellipsis";}
    else if(speech==JKReview)label=@"按住重录";
    else if(speech==JKDenied){label=@"麦克风设置";icon=@"gearshape";}
    else if(speech==JKFailure)label=@"按住重试";
    NSDictionary *style=@{NSFontAttributeName:[NSFont systemFontOfSize:24 weight:NSFontWeightSemibold],
                          NSForegroundColorAttributeName:NSColor.whiteColor};
    NSSize size=[label sizeWithAttributes:style];
    symbol(icon,31,NSColor.whiteColor,NSMidX(r)-size.width/2-8,NSMidY(r));
    [label drawAtPoint:NSMakePoint(NSMidX(r)+25-size.width/2,NSMidY(r)-size.height/2) withAttributes:style];
}
