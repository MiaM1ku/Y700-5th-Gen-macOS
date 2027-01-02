#pragma once
#import "ModelClient.h"

@interface JKModelSettings : NSObject<NSWindowDelegate,NSComboBoxDelegate>
@property NSWindow *window;
@property NSTextField *address,*status,*effortHint;
@property NSComboBox *model;
@property NSDictionary *catalog;
@property(nonatomic) NSArray *models;
@property NSString *lastID;
@property NSSecureTextField *key;
@property NSButton *enabled,*fetch,*test;
@property NSButton *context,*terms,*learn;
@property NSView *servicePage,*memoryPage;
@property NSSegmentedControl *pages;
@property NSTextView *words;
@property NSArray *loadedWords;
@property NSPopUpButton *protocol,*effort;
@property NSProgress *probe;
@end
static JKModelSettings *modelSettings;
static NSTextField *modelLabel(NSView *view,NSString *title,NSRect frame){
    NSTextField *label=[NSTextField labelWithString:title];
    label.frame=frame;
    [view addSubview:label];
    return label;
}
@implementation JKModelSettings
- (instancetype)init {
    if(!(self=[super init]))return nil;
    _window=[[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,540,464)
        styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
    _window.releasedWhenClosed=NO;
    _window.restorable=NO;
    _window.delegate=self;
    _window.title=@"语音输入 · 大模型设置";
    NSView *root=_window.contentView;
    _pages=[NSSegmentedControl segmentedControlWithLabels:@[@"模型服务",@"记忆与词库"] trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(selectPage:)];
    _pages.frame=NSMakeRect(130,417,280,31);
    _pages.selectedSegment=0;
    [root addSubview:_pages];
    _servicePage=[[NSView alloc] initWithFrame:NSMakeRect(0,110,540,296)];
    _servicePage.boundsOrigin=NSMakePoint(0,110);
    [root addSubview:_servicePage];
    NSView *v=_servicePage;
    _enabled=[NSButton checkboxWithTitle:@"离线识别后，使用大模型纠错" target:nil action:nil];
    _enabled.frame=NSMakeRect(24,362,480,26);
    [v addSubview:_enabled];
    NSTextField *privacy=modelLabel(v,@"服务商会收到听写原文和已启用的记忆参考，可能收取费用。音频留在本机。",NSMakeRect(26,335,490,22));
    privacy.textColor=NSColor.secondaryLabelColor;
    privacy.font=[NSFont systemFontOfSize:12];
    _protocol=[[NSPopUpButton alloc] initWithFrame:NSMakeRect(119,292,208,30) pullsDown:NO];
    [_protocol addItemsWithTitles:@[@"Responses",@"Chat Completions"]];
    _protocol.target=self;_protocol.action=@selector(changed:);
    [v addSubview:_protocol];
    _address=[NSTextField new];_model=[NSComboBox new];_key=[NSSecureTextField new];
    _model.numberOfVisibleItems=9;
    _model.intercellSpacing=NSMakeSize(0,5);
    _model.target=self;_model.action=@selector(changed:);
    _address.placeholderString=@"https://example.com/v1";
    _model.placeholderString=@"选择模型或输入模型 ID";
    NSArray *fields=@[_address,_key,_model];
    NSArray *labels=@[@"接口协议",@"服务地址",@"API Key",@"模型名称"];
    for(int i=0;i<4;i++){
        CGFloat y=294-43*i;
        modelLabel(v,labels[i],NSMakeRect(26,y+2,88,22)).alignment=NSTextAlignmentRight;
        if(i==0)continue;
        NSTextField *field=fields[i-1];
        field.frame=NSMakeRect(122,y,field==_key?246:355,27);
        field.usesSingleLineMode=YES;
        field.delegate=self;
        [v addSubview:field];
        NSButton *paste=[NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:@"doc.on.clipboard" accessibilityDescription:@"粘贴"] target:self action:@selector(pasteField:)];
        paste.tag=i;paste.toolTip=[@"粘贴" stringByAppendingString:labels[i]];
        paste.frame=NSMakeRect(480,y-2,36,30);
        [v addSubview:paste];
    }
    _fetch=[NSButton buttonWithTitle:@"获取模型" target:self action:@selector(fetchModels:)];
    _fetch.frame=NSMakeRect(370,206,109,31);
    _fetch.toolTip=@"使用当前地址和密钥获取模型列表";
    [v addSubview:_fetch];
    modelLabel(v,@"推理强度",NSMakeRect(26,124,88,22)).alignment=NSTextAlignmentRight;
    _effort=[[NSPopUpButton alloc] initWithFrame:NSMakeRect(119,120,180,30) pullsDown:NO];
    _effort.target=self;_effort.action=@selector(changed:);
    [v addSubview:_effort];
    _effortHint=modelLabel(v,@"",NSMakeRect(306,123,218,22));
    _effortHint.font=[NSFont systemFontOfSize:12];
    _effortHint.textColor=NSColor.secondaryLabelColor;
    [self updateEfforts:@""];
    _memoryPage=[[NSView alloc] initWithFrame:_servicePage.frame];
    _memoryPage.hidden=YES;
    [root addSubview:_memoryPage];
    _context=[NSButton checkboxWithTitle:@"发送同一输入框最近 3 条确认稿（10 分钟内）" target:nil action:nil];
    _context.frame=NSMakeRect(24,260,369,26);[_memoryPage addSubview:_context];
    NSButton *clear=[NSButton buttonWithTitle:@"清空上下文" target:self action:@selector(clearContext:)];
    clear.frame=NSMakeRect(396,257,122,32);[_memoryPage addSubview:clear];
    _terms=[NSButton checkboxWithTitle:@"发送本次匹配的词条（最多 8 条）" target:self action:@selector(toggleTerms:)];
    _terms.frame=NSMakeRect(24,226,273,26);[_memoryPage addSubview:_terms];
    _learn=[NSButton checkboxWithTitle:@"自动学习已确认的手动改词" target:nil action:nil];
    _learn.frame=NSMakeRect(296,226,226,26);[_memoryPage addSubview:_learn];
    modelLabel(_memoryPage,@"本机个人词库",NSMakeRect(26,188,150,21)).font=[NSFont boldSystemFontOfSize:13];
    modelLabel(_memoryPage,@"每行一个词或一组改法，例  指尖键盘 → 指间键盘",NSMakeRect(160,188,356,21)).textColor=NSColor.secondaryLabelColor;
    NSScrollView *list=[[NSScrollView alloc] initWithFrame:NSMakeRect(26,8,488,176)];
    list.hasVerticalScroller=YES;list.borderType=NSBezelBorder;
    _words=[[NSTextView alloc] initWithFrame:list.contentView.bounds];
    _words.richText=NO;_words.allowsUndo=YES;_words.automaticQuoteSubstitutionEnabled=NO;
    _words.automaticSpellingCorrectionEnabled=NO;_words.automaticTextReplacementEnabled=NO;
    _words.automaticDashSubstitutionEnabled=NO;_words.textContainerInset=NSMakeSize(6,6);
    _words.font=[NSFont systemFontOfSize:14];
    _words.autoresizingMask=NSViewWidthSizable;_words.textContainer.widthTracksTextView=YES;
    list.documentView=_words;[_memoryPage addSubview:list];
    v=root;
    _status=modelLabel(v,@"",NSMakeRect(26,65,490,36));
    _status.maximumNumberOfLines=2;
    _status.lineBreakMode=NSLineBreakByWordWrapping;
    _status.textColor=NSColor.secondaryLabelColor;
    _test=[NSButton buttonWithTitle:@"测试连接" target:self action:@selector(testConnection:)];
    _test.toolTip=@"发送一条固定测试句，可能消耗少量额度";
    _test.frame=NSMakeRect(20,23,110,36);[v addSubview:_test];
    NSButton *cancel=[NSButton buttonWithTitle:@"取消" target:_window action:@selector(performClose:)];
    cancel.frame=NSMakeRect(332,23,90,36);cancel.keyEquivalent=@"\e";[v addSubview:cancel];
    NSButton *save=[NSButton buttonWithTitle:@"保存" target:self action:@selector(save:)];
    save.frame=NSMakeRect(424,23,96,36);save.keyEquivalent=@"\r";[v addSubview:save];
    [_window center];
    return self;
}
- (void)selectPage:(id)sender {
    BOOL memory=_pages.selectedSegment==1;
    _servicePage.hidden=memory;_memoryPage.hidden=!memory;_test.hidden=memory;
    [self changed:nil];
}
- (void)clearContext:(id)sender {
    clearRecentSpeech();
    _status.stringValue=@"本机短期上下文已清空。";
}
- (void)toggleTerms:(id)sender {
    _learn.enabled=_terms.state==NSControlStateValueOn;
}
- (NSArray *)wordPairs {
    NSMutableArray *result=[NSMutableArray array];
    NSMutableSet *seen=[NSMutableSet set];
    NSInteger line=0;
    for(NSString *raw in [_words.string componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]){
        line++;
        NSString *item=trimModelString(raw);
        if(!item.length)continue;
        NSArray *pieces=[[item stringByReplacingOccurrencesOfString:@"->" withString:@"→"] componentsSeparatedByString:@"→"];
        NSString *from=trimModelString(pieces.firstObject),*to=trimModelString(pieces.lastObject);
        if(pieces.count>2 || !validVoiceTerm(from) || !validVoiceTerm(to) || [seen containsObject:termKey(from)]){
            _status.stringValue=[NSString stringWithFormat:@"第 %ld 行格式有误或重复。每个词最长 48 个字符。",(long)line];
            return nil;
        }
        if(result.count>=256){_status.stringValue=@"最多可保存 256 组词条。";return nil;}
        [seen addObject:termKey(from)];
        BOOL learned=NO;
        for(NSDictionary *old in _loadedWords)
            if([old[@"from"] isEqual:from] && [old[@"to"] isEqual:to]){learned=[old[@"learned"] boolValue];break;}
        [result addObject:@{@"from":from,@"to":to,@"learned":@(learned)}];
    }
    return result;
}
- (NSString *)modelID {
    NSString *value=trimModelString(_model.stringValue);
    NSInteger i=[_model indexOfItemWithObjectValue:value];
    return i>=0 && i<_models.count?_models[i][@"id"]:value;
}
- (void)updateEfforts:(NSString *)selected {
    _lastID=self.modelID;
    NSDictionary *entry=_catalog[_lastID];
    NSArray *levels=entry[@"levels"];
    NSDictionary *labels=@{@"none":@"关闭",@"minimal":@"极低",@"low":@"低",@"medium":@"中",@"high":@"高",@"xhigh":@"极高",@"max":@"最大"};
    [_effort removeAllItems];
    [_effort addItemWithTitle:@"服务商默认"];
    _effort.lastItem.representedObject=@"";
    for(NSString *value in levels?:@[@"none",@"minimal",@"low",@"medium",@"high",@"xhigh",@"max"]){
        [_effort addItemWithTitle:labels[value]?[NSString stringWithFormat:@"%@ (%@)",labels[value],value]:value];
        _effort.lastItem.representedObject=value;
    }
    NSInteger index=[_effort indexOfItemWithRepresentedObject:selected];
    [_effort selectItemAtIndex:index<0?0:index];
    _effort.enabled=_effort.numberOfItems>1;
    _effortHint.stringValue=levels?(levels.count?@"服务商提供的档位":@"此模型未提供可选档位"):@"可用档位取决于模型";
    _model.toolTip=entry[@"name"]?:_lastID;
}
- (void)setModels:(NSArray *)models {
    NSString *current=self.modelID;
    NSString *effort=_effort.selectedItem.representedObject;
    [_model removeAllItems];
    _models=models;
    NSMutableDictionary *catalog=[NSMutableDictionary dictionary];
    for(NSDictionary *item in models){
        catalog[item[@"id"]]=item;
        NSString *title=item[@"id"];
        if(![item[@"name"] isEqual:title])title=[NSString stringWithFormat:@"%@ · %@",title,item[@"name"]];
        [_model addItemWithObjectValue:title];
    }
    _catalog=catalog;
    if(!current.length && models.count==1)current=models.firstObject[@"id"];
    _model.stringValue=current;
    [self updateEfforts:effort];
}
- (void)changed:(id)sender {
    [_probe cancel];_probe=nil;_test.enabled=_fetch.enabled=YES;
    if(sender==_address || sender==_key)[self setModels:@[]];
    if(![self.modelID isEqual:_lastID])[self updateEfforts:@""];
    NSDictionary *saved=[NSUserDefaults.standardUserDefaults dictionaryForKey:modelPreference];
    BOOL same=[trimModelString(_address.stringValue) isEqual:saved[@"base"]];
    BOOL stored=same && [saved[@"localKey"] boolValue] && [NSFileManager.defaultManager fileExistsAtPath:modelKeyFile().path];
    _key.placeholderString=stored?@"已保存，留空沿用":@"输入密钥";
    NSString *name=_catalog[self.modelID][@"name"];
    if(!_memoryPage.hidden)_status.stringValue=@"词库跨应用共用。上下文仅在内存中保留，退出后清空。";
    else if(same && !stored && [saved[@"hasKey"] boolValue] && !_key.stringValue.length)
        _status.stringValue=@"密钥已改为本机文件保存。请重新填写 API Key，保存后恢复纠错。";
    else if(name && ![name isEqual:self.modelID])_status.stringValue=name;
    else _status.stringValue=@"密钥以明文保存在本机。测试连接会发送固定例句。";
}
- (void)comboBoxSelectionDidChange:(NSNotification *)n {
    if(_model.indexOfSelectedItem<0)return;
    _model.stringValue=_models[_model.indexOfSelectedItem][@"id"];
    [self changed:_model];
}
- (void)controlTextDidChange:(NSNotification *)n {
    [self changed:n.object];
}
- (void)pasteField:(NSButton *)sender {
    NSString *s=[NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
    if(!s.length)return;
    [_window makeFirstResponder:nil];
    NSTextField *field=@[_address,_key,_model][sender.tag-1];
    field.stringValue=trimModelString(s);
    [self changed:field];
}
- (void)show {
    if(!_window.isVisible){
        NSDictionary *saved=[NSUserDefaults.standardUserDefaults dictionaryForKey:modelPreference];
        _enabled.state=[saved[@"enabled"] boolValue];
        _address.stringValue=saved[@"base"]?:@"";
        _model.stringValue=saved[@"model"]?:@"";
        [self setModels:@[]];
        _key.stringValue=@"";
        [_protocol selectItemAtIndex:[saved[@"chat"] boolValue]];
        [self updateEfforts:modelEffort(saved)];
        NSDictionary *options=memoryOptions();
        _context.state=[options[@"context"] boolValue];
        _terms.state=[options[@"terms"] boolValue];
        _learn.state=[options[@"learn"] boolValue];
        [self toggleTerms:nil];
        _loadedWords=[NSUserDefaults.standardUserDefaults arrayForKey:vocabularyPreference]?:@[];
        NSMutableArray *lines=[NSMutableArray array];
        for(NSDictionary *pair in _loadedWords)
            [lines addObject:[pair[@"from"] isEqual:pair[@"to"]]?pair[@"to"]:[NSString stringWithFormat:@"%@ → %@",pair[@"from"],pair[@"to"]]];
        _words.string=[lines componentsJoinedByString:@"\n"];
        [_words.undoManager removeAllActions];
        [self selectPage:nil];
    }
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}
- (void)windowWillClose:(NSNotification *)note {
    [_probe cancel];_probe=nil;
    [_window makeFirstResponder:nil];
    _key.stringValue=@"";
}
- (NSDictionary *)serviceConfig {
    NSDictionary *saved=[NSUserDefaults.standardUserDefaults dictionaryForKey:modelPreference];
    NSString *base=trimModelString(_address.stringValue);
    NSString *key=trimModelString(_key.stringValue);
    BOOL reuse=[base isEqual:saved[@"base"]] && [saved[@"localKey"] boolValue] && [NSFileManager.defaultManager fileExistsAtPath:modelKeyFile().path];
    return @{@"enabled":@(_enabled.state==NSControlStateValueOn),@"base":base,
        @"model":self.modelID,@"effort":_effort.selectedItem.representedObject?:@"",
        @"chat":@(_protocol.indexOfSelectedItem==1),@"localKey":@(key.length || reuse)};
}
- (NSDictionary *)configForTest:(BOOL)test {
    NSDictionary *cfg=[self serviceConfig];
    NSString *key=trimModelString(_key.stringValue);
    if(!test && !_enabled.state && !key.length && (!modelEndpoint(cfg) || ![cfg[@"model"] length])){
        NSMutableDictionary *offline=[[NSUserDefaults.standardUserDefaults dictionaryForKey:modelPreference] mutableCopy]?:[NSMutableDictionary dictionary];
        offline[@"enabled"]=@NO;
        return offline;
    }
    if(!modelEndpoint(cfg) || ![cfg[@"model"] length]){
        _status.stringValue=@"请检查服务地址、接口协议和模型 ID。";return nil;
    }
    if((test || _enabled.state) && ![cfg[@"localKey"] boolValue]){
        _status.stringValue=@"请填写当前服务地址对应的 API Key。";return nil;
    }
    return cfg;
}
- (void)fetchModels:(id)sender {
    NSDictionary *cfg=[self serviceConfig];
    if(!modelListEndpoint(cfg)){_status.stringValue=@"请填写完整的 HTTP 或 HTTPS 服务地址。";return;}
    if(![cfg[@"localKey"] boolValue]){_status.stringValue=@"请填写当前服务地址对应的 API Key。";return;}
    _test.enabled=_fetch.enabled=NO;
    _status.stringValue=@"正在获取模型列表…";
    _probe=requestModel(cfg,trimModelString(_key.stringValue),nil,^(id models,NSString *error){
        self.probe=nil;self.test.enabled=self.fetch.enabled=YES;
        if(error){self.status.stringValue=error;return;}
        [self setModels:models];
        self.status.stringValue=[NSString stringWithFormat:@"已获取 %lu 个模型%@",(unsigned long)[models count],
            self.modelID.length && !self.catalog[self.modelID]?@"，当前填写的 ID 不在列表中。":@"。"];
    });
}
- (void)testConnection:(id)sender {
    NSDictionary *cfg=[self configForTest:YES];
    if(!cfg)return;
    _test.enabled=_fetch.enabled=NO;
    _status.stringValue=@"正在测试…";
    double start=NSProcessInfo.processInfo.systemUptime;
    _probe=requestCorrection(cfg,trimModelString(_key.stringValue),@"嗯，明天下午三点开会。",^(NSString *s,NSString *error){
        self.probe=nil;self.test.enabled=self.fetch.enabled=YES;
        self.status.stringValue=error?:[NSString stringWithFormat:@"连接成功，完整回复用时 %.2f 秒",NSProcessInfo.processInfo.systemUptime-start];
    });
}
- (void)save:(id)sender {
    NSArray *pairs=[self wordPairs];
    if(!pairs){_pages.selectedSegment=1;_memoryPage.hidden=NO;_servicePage.hidden=_test.hidden=YES;return;}
    NSDictionary *cfg=[self configForTest:NO];
    if(!cfg)return;
    NSString *key=trimModelString(_key.stringValue);
    if(key.length && !writeModelKey(cfg[@"base"],key)){
        _status.stringValue=@"密钥未能保存，请检查输入和本机文件权限。";return;
    }
    NSUserDefaults *store=NSUserDefaults.standardUserDefaults;
    NSDictionary *previous=[store dictionaryForKey:modelPreference];
    if(!_context.state || !_enabled.state || ![previous[@"base"] isEqual:cfg[@"base"]] || key.length)clearRecentSpeech();
    [store setObject:@{@"context":@(_context.state==NSControlStateValueOn),@"terms":@(_terms.state==NSControlStateValueOn),
                       @"learn":@(_learn.state==NSControlStateValueOn)} forKey:memoryPreference];
    [store setObject:pairs forKey:vocabularyPreference];
    [store setObject:cfg forKey:modelPreference];
    [_window close];
}
@end
void juniorShowModelSettings(void){
    if(!modelSettings)modelSettings=[JKModelSettings new];
    [modelSettings show];
}
bool juniorSettingsKey(CGEventRef event){
    NSWindow *window=modelSettings.window;
    if(!window.isKeyWindow)return false;
    if(CGEventGetType(event)==kCGEventKeyDown){
        NSEvent *e=[NSEvent eventWithCGEvent:event];
        NSResponder *editor=window.firstResponder;
        if([editor isKindOfClass:NSTextView.class]){
            if(e.modifierFlags&NSEventModifierFlagCommand)[editor performKeyEquivalent:e];
            else [editor keyDown:e];
        }
    }
    return true;
}
