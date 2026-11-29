import re
p = 'test/nlu_mega_train.py'
s = open(p, encoding='utf-8').read()

fixes = {
    '今天空气质量指数': ('HOME','CHAT/agent'),
    '今天花粉浓度': ('HOME','CHAT/agent'),
    '看看温度多少': ('CHAT','CHAT/agent'),
    '看看湿度多少': ('CHAT','CHAT/agent'),
    '室内温度怎么样': ('CHAT','CHAT/agent'),
    '室内湿度怎么样': ('CHAT','CHAT/agent'),
    '室外温度多少': ('CHAT','CHAT/agent'),
    '室外湿度多少': ('CHAT','CHAT/agent'),
    '家里温度多少': ('CHAT','CHAT/agent'),
    '家里湿度多少': ('CHAT','CHAT/agent'),
    '房间温度多少': ('CHAT','CHAT/agent'),
    '房间湿度多少': ('CHAT','CHAT/agent'),
    '客厅温度多少': ('CHAT','CHAT/agent'),
    '卧室湿度多少': ('CHAT','CHAT/agent'),
    '略微调高一点': ('CHAT','CHAT/agent'),
    '略微调低一点': ('CHAT','CHAT/agent'),
    '一点点亮': ('CHAT','CHAT/agent'),
    '一点点暗': ('CHAT','CHAT/agent'),
    '再多一点光': ('CHAT','CHAT/agent'),
    '再少一点光': ('CHAT','CHAT/agent'),
    '再多一点声': ('CHAT','CHAT/agent'),
    '再少一点声': ('CHAT','CHAT/agent'),
    '淘宝搜一下手机壳': ('PHONE','PHONE/other'),
    '京东搜一下耳机': ('PHONE','PHONE/other'),
    '找个充电桩': ('PHONE','PHONE/other'),
    '帮我记录体重': ('CLOUD','CLOUD/query'),
    '帮我记录运动': ('CLOUD','CLOUD/query'),
    '唱首儿歌': ('MEDIA','MEDIA/music'),
    '放首儿歌': ('MEDIA','MEDIA/music'),
    '帮我记一下WiFi密码': ('PHONE','PHONE/other'),
    '看看这个月的计划': ('CHAT','CHAT/agent'),
    '查一下去年今天': ('CHAT','CHAT/agent'),
    '看看历史上的今天': ('CHAT','CHAT/agent'),
    '标记完成': ('CHAT','CHAT/agent'),
    '待会提醒我': ('CLOUD','CLOUD/query'),
    '一会提醒我': ('CLOUD','CLOUD/query'),
    '回头提醒我': ('CLOUD','CLOUD/query'),
    '稍后提醒我': ('CLOUD','CLOUD/query'),
    '等一下提醒我': ('CLOUD','CLOUD/query'),
    '明天这个时候提醒': ('CLOUD','CLOUD/query'),
    '后天提醒我': ('CLOUD','CLOUD/query'),
    '下周提醒我': ('CLOUD','CLOUD/query'),
    '下个月提醒我': ('CLOUD','CLOUD/query'),
    '每天提醒我': ('CLOUD','CLOUD/query'),
    '每周提醒我': ('CLOUD','CLOUD/query'),
    '每月提醒我': ('CLOUD','CLOUD/query'),
    '老公帮我开灯': ('HOME','MIoT'),
    '老婆帮我关灯': ('HOME','MIoT'),
    '宝贝帮我放歌': ('MEDIA','MEDIA/music'),
    '妈妈帮我设闹钟': ('PHONE','PHONE/alarm'),
    '儿子帮我关电视': ('HOME','MIoT'),
    '女儿帮我开空调': ('HOME','MIoT'),
    '小爱帮我开灯': ('HOME','MIoT'),
    '小爱帮我关空调': ('HOME','MIoT'),
    '小爱帮我放歌': ('MEDIA','MEDIA/music'),
    '开启起床模式': ('PHONE','PHONE/alarm'),
    '开启静音模式': ('PHONE','PHONE/other'),
    '开启节能模式': ('CHAT','CHAT/agent'),
    '开启派对模式': ('CHAT','CHAT/agent'),
    '开启会客模式': ('CHAT','CHAT/agent'),
    '开启工作模式': ('CHAT','CHAT/agent'),
    '开启休息模式': ('CHAT','CHAT/agent'),
    '开启运动模式': ('CHAT','CHAT/agent'),
    '开启烹饪模式': ('CHAT','CHAT/agent'),
    '开启沐浴模式': ('CHAT','CHAT/agent'),
    '开启浪漫模式': ('CHAT','CHAT/agent'),
    '开启儿童模式': ('CHAT','CHAT/agent'),
    '开启老人模式': ('CHAT','CHAT/agent'),
    '把音量调到20': ('PHONE','PHONE/other'),
    '把音量调到80': ('PHONE','PHONE/other'),
    '音量调到0': ('PHONE','PHONE/other'),
    '静音播放': ('PHONE','PHONE/other'),
    '取消静音': ('PHONE','PHONE/other'),
    '打开音效': ('CHAT','CHAT/agent'),
    '关闭音效': ('CHAT','CHAT/agent'),
    '切换音效': ('CHAT','CHAT/agent'),
    '删除这首': ('CHAT','CHAT/agent'),
    '取消收藏': ('CHAT','CHAT/agent'),
    '声音在空气中传播多快': ('PHONE','PHONE/other'),
}

count = 0
miss = 0
for text, (dom, route) in fixes.items():
    pat = re.compile(r'\("' + re.escape(text) + r'", \'(\w+)\', \'([^\']+)\'\)')
    def repl(m):
        global count
        count += 1
        return f"('{text}', '{dom}', '{route}')"
    s2 = pat.sub(repl, s)
    if s2 == s:
        print(f'  MISS: {text}')
        miss += 1
    s = s2

open(p, 'w', encoding='utf-8').write(s)
print(f'  Replaced {count}, missed {miss}')
