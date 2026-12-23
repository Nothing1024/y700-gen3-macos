// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room C++17 Pinyin syllable segmenter and Chinese candidate engine for TB321FU Liquid Glass Keyboard.
// Zero GPL dependencies; supports optional runtime dlopen("librime.1.dylib") if user installs BSD-3 librime.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace tb321fupinyin {

struct LexiconEntry {
    const char *pinyin;
    const char *candidates[6];  // null-terminated list
};

// Curated clean-room everyday Mandarin Pinyin lexicon (common phrases + single characters).
static const LexiconEntry kBuiltinLexicon[] = {
    // High-frequency everyday 2-4 char phrases (concatenated pinyin without spaces)
    {"nihao", {"你好", "拟好", nullptr}},
    {"xiexie", {"谢谢", "写写", nullptr}},
    {"duibuqi", {"对不起", nullptr}},
    {"meiguanxi", {"没关系", nullptr}},
    {"zaijian", {"再见", nullptr}},
    {"zaoshanghao", {"早上好", nullptr}},
    {"wanshanghao", {"晚上好", nullptr}},
    {"wanan", {"晚安", nullptr}},
    {"shenme", {"什么", nullptr}},
    {"weishenme", {"为什么", nullptr}},
    {"zenme", {"怎么", nullptr}},
    {"zenmeyang", {"怎么样", nullptr}},
    {"keyi", {"可以", "刻意", nullptr}},
    {"bukeyi", {"不可以", nullptr}},
    {"meiyou", {"没有", nullptr}},
    {"zhidao", {"知道", nullptr}},
    {"buzhidao", {"不知道", nullptr}},
    {"xihuan", {"喜欢", nullptr}},
    {"xuyao", {"需要", nullptr}},
    {"mingbai", {"明白", nullptr}},
    {"kaishi", {"开始", nullptr}},
    {"jieshu", {"结束", nullptr}},
    {"jixu", {"继续", nullptr}},
    {"wancheng", {"完成", nullptr}},
    {"quxiao", {"取消", nullptr}},
    {"queding", {"确定", nullptr}},
    {"baocun", {"保存", nullptr}},
    {"shanchu", {"删除", nullptr}},
    {"sousuo", {"搜索", nullptr}},
    {"shezhi", {"设置", nullptr}},
    {"xitong", {"系统", nullptr}},
    {"pingban", {"平板", nullptr}},
    {"diannao", {"电脑", nullptr}},
    {"shouji", {"手机", nullptr}},
    {"jianpan", {"键盘", nullptr}},
    {"shubiao", {"鼠标", nullptr}},
    {"chukongban", {"触控板", nullptr}},
    {"pingmu", {"屏幕", nullptr}},
    {"wangluo", {"网络", nullptr}},
    {"lanya", {"蓝牙", nullptr}},
    {"dianchi", {"电池", nullptr}},
    {"chongdian", {"充电", nullptr}},
    {"liangdu", {"亮度", nullptr}},
    {"yinliang", {"音量", nullptr}},
    {"chongqi", {"重启", nullptr}},
    {"guanji", {"关机", nullptr}},
    {"suoping", {"锁屏", nullptr}},
    {"jiesuo", {"解锁", nullptr}},
    {"mima", {"密码", nullptr}},
    {"wenjian", {"文件", nullptr}},
    {"daima", {"代码", nullptr}},
    {"chengxu", {"程序", nullptr}},
    {"ruanjian", {"软件", nullptr}},
    {"yingyong", {"应用", nullptr}},
    {"youxi", {"游戏", nullptr}},
    {"shipin", {"视频", nullptr}},
    {"yinyue", {"音乐", nullptr}},
    {"tupian", {"图片", nullptr}},
    {"liulanqi", {"浏览器", nullptr}},
    {"zhongduan", {"终端", nullptr}},
    {"jintian", {"今天", nullptr}},
    {"mingtian", {"明天", nullptr}},
    {"zuotian", {"昨天", nullptr}},
    {"xianzai", {"现在", nullptr}},
    {"shijian", {"时间", nullptr}},
    {"wenti", {"问题", nullptr}},
    {"jiejue", {"解决", nullptr}},
    {"ceshi", {"测试", nullptr}},
    {"zhengchang", {"正常", nullptr}},
    {"kending", {"肯定", nullptr}},
    {"yiding", {"一定", nullptr}},
    {"yijing", {"已经", nullptr}},
    {"yinwei", {"因为", nullptr}},
    {"suoyi", {"所以", nullptr}},
    {"danshi", {"但是", nullptr}},
    {"ruguo", {"如果", nullptr}},
    {"huozhe", {"或者", nullptr}},
    {"erqie", {"而且", nullptr}},
    {"suiran", {"虽然", nullptr}},
    {"ranhou", {"然后", nullptr}},
    {"zheli", {"这里", nullptr}},
    {"nali", {"那里", nullptr}},
    {"women", {"我们", nullptr}},
    {"nimen", {"你们", nullptr}},
    {"tamen", {"他们", "她们", "它们", nullptr}},
    {"ziji", {"自己", nullptr}},
    {"dajia", {"大家", nullptr}},
    {"pengyou", {"朋友", nullptr}},
    {"gongzuo", {"工作", nullptr}},
    {"xuexi", {"学习", nullptr}},
    {"xiuxi", {"休息", nullptr}},
    {"chifan", {"吃饭", nullptr}},
    {"shuijiao", {"睡觉", nullptr}},
    {"kafei", {"咖啡", nullptr}},
    {"zhongguo", {"中国", nullptr}},
    {"beijing", {"北京", nullptr}},
    {"shanghai", {"上海", nullptr}},
    {"shenzhen", {"深圳", nullptr}},
    {"hangzhou", {"杭州", nullptr}},
    {"zhengjiuzhe", {"拯救者", nullptr}},
    {"lianxiang", {"联想", nullptr}},
    {"shuaji", {"刷机", nullptr}},
    {"qudong", {"驱动", nullptr}},
    {"neihe", {"内核", nullptr}},
    {"xingneng", {"性能", nullptr}},
    {"wending", {"稳定", nullptr}},
    {"liuchang", {"流畅", nullptr}},
    {"shiyong", {"使用", "实用", nullptr}},
    {"anzhuang", {"安装", nullptr}},
    {"xiazai", {"下载", nullptr}},
    {"shangchuan", {"上传", nullptr}},
    {"gengxin", {"更新", nullptr}},
    {"beifen", {"备份", nullptr}},
    {"huifu", {"恢复", "回复", nullptr}},
    {"fuzhi", {"复制", nullptr}},
    {"zhantie", {"粘贴", nullptr}},
    {"qiehuan", {"切换", nullptr}},
    {"dakai", {"打开", nullptr}},
    {"guanbi", {"关闭", nullptr}},
    {"yuancheng", {"远程", nullptr}},
    {"zhuomian", {"桌面", nullptr}},
    {"chuangkou", {"窗口", nullptr}},
    {"shuru", {"输入", nullptr}},
    {"shurufa", {"输入法", nullptr}},
    {"zhongwen", {"中文", nullptr}},
    {"yingwen", {"英文", nullptr}},

    // Single syllables (most frequent Chinese characters)
    {"a", {"啊", "阿", "爱", nullptr}},
    {"ai", {"爱", "矮", "哎", "哀", nullptr}},
    {"an", {"安", "按", "暗", "岸", "案", nullptr}},
    {"ang", {"昂", nullptr}},
    {"ao", {"奥", "傲", "熬", nullptr}},
    {"ba", {"把", "吧", "八", "爸", "巴", "拔"}},
    {"bai", {"白", "百", "摆", "败", "拜", nullptr}},
    {"ban", {"办", "半", "班", "版", "板", "搬"}},
    {"bang", {"帮", "棒", "绑", "榜", nullptr}},
    {"bao", {"包", "报", "保", "宝", "抱", "爆"}},
    {"bei", {"被", "北", "备", "背", "杯", "倍"}},
    {"ben", {"本", "笨", "奔", nullptr}},
    {"bi", {"比", "必", "笔", "闭", "币", "壁"}},
    {"bian", {"变", "边", "便", "编", "遍", nullptr}},
    {"biao", {"表", "标", nullptr}},
    {"bie", {"别", nullptr}},
    {"bin", {"宾", "滨", nullptr}},
    {"bing", {"并", "病", "冰", "兵", nullptr}},
    {"bo", {"波", "播", "博", "拨", nullptr}},
    {"bu", {"不", "步", "部", "补", "布", nullptr}},
    {"ca", {"擦", nullptr}},
    {"cai", {"才", "菜", "采", "猜", "财", "材"}},
    {"can", {"参", "餐", "残", nullptr}},
    {"cang", {"藏", "仓", nullptr}},
    {"cao", {"草", "操", "槽", nullptr}},
    {"ce", {"测", "策", "侧", "册", nullptr}},
    {"ceng", {"层", "曾", nullptr}},
    {"cha", {"查", "差", "茶", "插", nullptr}},
    {"chai", {"拆", nullptr}},
    {"chan", {"产", "缠", nullptr}},
    {"chang", {"长", "常", "场", "厂", "唱", "畅"}},
    {"chao", {"超", "朝", "吵", "抄", nullptr}},
    {"che", {"车", "撤", "彻", nullptr}},
    {"chen", {"陈", "沉", "趁", "晨", nullptr}},
    {"cheng", {"成", "程", "城", "称", "承", "乘"}},
    {"chi", {"吃", "持", "迟", "尺", "池", nullptr}},
    {"chong", {"重", "充", "冲", "虫", nullptr}},
    {"chou", {"抽", "愁", "丑", nullptr}},
    {"chu", {"出", "处", "初", "除", "触", "储"}},
    {"chuan", {"传", "穿", "船", "串", nullptr}},
    {"chuang", {"窗", "创", "床", nullptr}},
    {"chui", {"吹", "垂", nullptr}},
    {"chun", {"春", "纯", nullptr}},
    {"ci", {"次", "此", "词", "磁", nullptr}},
    {"cong", {"从", "聪", "匆", nullptr}},
    {"cu", {"粗", "促", "醋", nullptr}},
    {"cuan", {"窜", nullptr}},
    {"cui", {"脆", "催", nullptr}},
    {"cun", {"存", "村", "寸", nullptr}},
    {"cuo", {"错", "措", nullptr}},
    {"da", {"大", "打", "达", "答", "搭", nullptr}},
    {"dai", {"带", "代", "待", "戴", "袋", "呆"}},
    {"dan", {"但", "单", "蛋", "淡", "担", "弹"}},
    {"dang", {"当", "党", "档", "挡", nullptr}},
    {"dao", {"到", "道", "导", "倒", "刀", "岛"}},
    {"de", {"的", "得", "地", "德", nullptr}},
    {"deng", {"等", "灯", "登", nullptr}},
    {"di", {"地", "第", "低", "底", "点", "弟"}},
    {"dian", {"点", "电", "店", "典", "垫", nullptr}},
    {"diao", {"掉", "调", "吊", "钓", nullptr}},
    {"die", {"跌", "叠", "蝶", nullptr}},
    {"ding", {"定", "顶", "订", "钉", nullptr}},
    {"diu", {"丢", nullptr}},
    {"dong", {"动", "东", "懂", "冬", "洞", nullptr}},
    {"dou", {"都", "豆", "斗", "抖", nullptr}},
    {"du", {"度", "读", "都", "独", "堵", "毒"}},
    {"duan", {"段", "短", "断", "端", nullptr}},
    {"dui", {"对", "队", "堆", nullptr}},
    {"dun", {"顿", "盾", "蹲", nullptr}},
    {"duo", {"多", "朵", "躲", "夺", nullptr}},
    {"e", {"额", "饿", "恶", "鹅", nullptr}},
    {"en", {"嗯", "恩", nullptr}},
    {"er", {"而", "二", "儿", "耳", "尔", nullptr}},
    {"fa", {"发", "法", "罚", "乏", nullptr}},
    {"fan", {"反", "翻", "饭", "烦", "范", "泛"}},
    {"fang", {"放", "方", "房", "防", "访", nullptr}},
    {"fei", {"非", "飞", "费", "废", "肥", nullptr}},
    {"fen", {"分", "份", "粉", "纷", "奋", nullptr}},
    {"feng", {"风", "封", "丰", "峰", "疯", nullptr}},
    {"fou", {"否", nullptr}},
    {"fu", {"服", "复", "付", "副", "父", "附"}},
    {"ga", {"嘎", nullptr}},
    {"gai", {"改", "该", "盖", "概", nullptr}},
    {"gan", {"感", "干", "敢", "赶", "甘", nullptr}},
    {"gang", {"刚", "钢", "港", "岗", nullptr}},
    {"gao", {"高", "告", "搞", "稿", nullptr}},
    {"ge", {"个", "各", "哥", "歌", "格", "隔"}},
    {"gei", {"给", nullptr}},
    {"gen", {"跟", "根", nullptr}},
    {"geng", {"更", "耕", nullptr}},
    {"gong", {"工", "公", "共", "功", "供", "攻"}},
    {"gou", {"够", "购", "构", "狗", "沟", nullptr}},
    {"gu", {"古", "固", "故", "股", "鼓", "谷"}},
    {"gua", {"挂", "刮", "瓜", nullptr}},
    {"guai", {"怪", "乖", "拐", nullptr}},
    {"guan", {"关", "管", "观", "官", "惯", "馆"}},
    {"guang", {"光", "广", "逛", nullptr}},
    {"gui", {"规", "贵", "归", "轨", "鬼", "柜"}},
    {"gun", {"滚", "棍", nullptr}},
    {"guo", {"过", "国", "果", "锅", nullptr}},
    {"ha", {"哈", nullptr}},
    {"hai", {"还", "海", "害", "孩", "嗨", nullptr}},
    {"han", {"汉", "含", "喊", "寒", "汗", "焊"}},
    {"hang", {"行", "航", "杭", nullptr}},
    {"hao", {"好", "号", "耗", "毫", "豪", nullptr}},
    {"he", {"和", "合", "喝", "河", "核", "盒"}},
    {"hei", {"黑", "嘿", nullptr}},
    {"hen", {"很", "狠", "恨", "痕", nullptr}},
    {"heng", {"横", "恒", "衡", nullptr}},
    {"hong", {"红", "宏", "洪", "哄", nullptr}},
    {"hou", {"后", "候", "厚", "猴", nullptr}},
    {"hu", {"户", "护", "互", "呼", "湖", "糊"}},
    {"hua", {"话", "花", "画", "化", "滑", "划"}},
    {"huai", {"坏", "怀", nullptr}},
    {"huan", {"换", "还", "欢", "环", "缓", "患"}},
    {"huang", {"黄", "慌", "皇", "荒", nullptr}},
    {"hui", {"会", "回", "灰", "汇", "挥", "毁"}},
    {"hun", {"混", "婚", "昏", "魂", nullptr}},
    {"huo", {"或", "活", "火", "获", "货", "伙"}},
    {"ji", {"机", "几", "级", "记", "及", "极"}},
    {"jia", {"加", "家", "价", "假", "架", "佳"}},
    {"jian", {"见", "间", "件", "建", "简", "键"}},
    {"jiang", {"将", "讲", "降", "江", "奖", nullptr}},
    {"jiao", {"叫", "教", "交", "角", "较", "脚"}},
    {"jie", {"接", "解", "结", "节", "界", "借"}},
    {"jin", {"进", "今", "金", "近", "仅", "紧"}},
    {"jing", {"经", "精", "静", "景", "京", "镜"}},
    {"jiong", {"窘", nullptr}},
    {"jiu", {"就", "九", "久", "旧", "救", "酒"}},
    {"ju", {"局", "具", "据", "句", "举", "距"}},
    {"juan", {"卷", "捐", nullptr}},
    {"jue", {"觉", "决", "绝", "掘", nullptr}},
    {"jun", {"均", "军", "君", nullptr}},
    {"ka", {"卡", "咖", nullptr}},
    {"kai", {"开", "凯", nullptr}},
    {"kan", {"看", "砍", "刊", nullptr}},
    {"kang", {"抗", "康", nullptr}},
    {"kao", {"考", "靠", "烤", nullptr}},
    {"ke", {"可", "科", "客", "刻", "课", "克"}},
    {"ken", {"肯", "啃", nullptr}},
    {"keng", {"坑", nullptr}},
    {"kong", {"空", "控", "恐", "孔", nullptr}},
    {"kou", {"口", "扣", nullptr}},
    {"ku", {"库", "苦", "酷", "哭", "裤", nullptr}},
    {"kua", {"跨", "夸", nullptr}},
    {"kuai", {"快", "块", "筷", nullptr}},
    {"kuan", {"宽", "款", nullptr}},
    {"kuang", {"框", "况", "狂", "矿", nullptr}},
    {"kui", {"亏", "愧", "馈", nullptr}},
    {"kun", {"困", "捆", nullptr}},
    {"kuo", {"扩", "阔", "括", nullptr}},
    {"la", {"拉", "啦", "辣", "蜡", nullptr}},
    {"lai", {"来", "赖", nullptr}},
    {"lan", {"蓝", "栏", "懒", "烂", "拦", nullptr}},
    {"lang", {"浪", "朗", "狼", "廊", nullptr}},
    {"lao", {"老", "劳", "牢", "捞", nullptr}},
    {"le", {"了", "乐", "勒", nullptr}},
    {"lei", {"类", "累", "雷", "泪", nullptr}},
    {"leng", {"冷", "愣", nullptr}},
    {"li", {"里", "力", "理", "离", "立", "利"}},
    {"lia", {"俩", nullptr}},
    {"lian", {"连", "联", "脸", "练", "链", "恋"}},
    {"liang", {"两", "亮", "量", "凉", "良", "粮"}},
    {"liao", {"了", "聊", "料", "疗", nullptr}},
    {"lie", {"列", "裂", "烈", "猎", nullptr}},
    {"lin", {"临", "林", "邻", "淋", nullptr}},
    {"ling", {"零", "领", "另", "令", "灵", "铃"}},
    {"liu", {"流", "留", "六", "刘", "览", "柳"}},
    {"long", {"龙", "笼", "拢", nullptr}},
    {"lou", {"楼", "漏", "露", nullptr}},
    {"lu", {"路", "录", "陆", "露", "炉", "鲁"}},
    {"lv", {"率", "绿", "旅", "律", "滤", nullptr}},
    {"luan", {"乱", "卵", nullptr}},
    {"lue", {"略", nullptr}},
    {"lun", {"论", "轮", "伦", nullptr}},
    {"luo", {"落", "罗", "逻", "螺", nullptr}},
    {"ma", {"吗", "妈", "马", "码", "嘛", "麻"}},
    {"mai", {"买", "卖", "迈", "脉", "埋", nullptr}},
    {"man", {"满", "慢", "漫", "蛮", nullptr}},
    {"mang", {"忙", "盲", "茫", nullptr}},
    {"mao", {"猫", "毛", "帽", "冒", "贸", nullptr}},
    {"me", {"么", nullptr}},
    {"mei", {"没", "每", "美", "妹", "煤", "梅"}},
    {"men", {"们", "门", "闷", nullptr}},
    {"meng", {"梦", "猛", "萌", "蒙", nullptr}},
    {"mi", {"密", "米", "迷", "秘", "蜜", nullptr}},
    {"mian", {"面", "免", "棉", "眠", nullptr}},
    {"miao", {"秒", "描", "妙", "苗", "庙", nullptr}},
    {"mie", {"灭", nullptr}},
    {"min", {"民", "敏", "皿", nullptr}},
    {"ming", {"明", "名", "命", "鸣", nullptr}},
    {"miu", {"谬", nullptr}},
    {"mo", {"模", "末", "莫", "摸", "默", "魔"}},
    {"mou", {"某", "谋", nullptr}},
    {"mu", {"目", "木", "母", "幕", "牧", nullptr}},
    {"na", {"那", "拿", "哪", "纳", "呐", nullptr}},
    {"nai", {"耐", "奶", "奈", nullptr}},
    {"nan", {"难", "南", "男", nullptr}},
    {"nang", {"囊", nullptr}},
    {"nao", {"脑", "闹", "恼", nullptr}},
    {"ne", {"呢", nullptr}},
    {"nei", {"内", nullptr}},
    {"nen", {"嫩", nullptr}},
    {"neng", {"能", nullptr}},
    {"ni", {"你", "拟", "泥", "逆", "尼", nullptr}},
    {"nian", {"年", "念", "粘", "碾", nullptr}},
    {"niang", {"娘", "酿", nullptr}},
    {"niao", {"鸟", "尿", nullptr}},
    {"nie", {"捏", nullptr}},
    {"nin", {"您", nullptr}},
    {"ning", {"宁", "凝", "拧", nullptr}},
    {"niu", {"牛", "扭", "纽", nullptr}},
    {"nong", {"弄", "农", "浓", nullptr}},
    {"nu", {"努", "怒", "奴", nullptr}},
    {"nv", {"女", nullptr}},
    {"nuan", {"暖", nullptr}},
    {"nue", {"虐", nullptr}},
    {"nuo", {"诺", "挪", nullptr}},
    {"o", {"哦", nullptr}},
    {"ou", {"偶", "欧", nullptr}},
    {"pa", {"怕", "爬", "趴", "帕", nullptr}},
    {"pai", {"排", "拍", "派", "牌", nullptr}},
    {"pan", {"盘", "判", "盼", "攀", nullptr}},
    {"pang", {"旁", "胖", "庞", nullptr}},
    {"pao", {"跑", "泡", "抛", "炮", nullptr}},
    {"pei", {"配", "陪", "赔", "培", nullptr}},
    {"pen", {"喷", "盆", nullptr}},
    {"peng", {"碰", "朋", "捧", "棚", nullptr}},
    {"pi", {"批", "皮", "匹", "疲", "脾", nullptr}},
    {"pian", {"片", "偏", "篇", "骗", nullptr}},
    {"piao", {"票", "飘", "漂", nullptr}},
    {"pie", {"撇", nullptr}},
    {"pin", {"品", "拼", "频", "贫", nullptr}},
    {"ping", {"平", "屏", "评", "凭", "瓶", nullptr}},
    {"po", {"破", "迫", "坡", "颇", nullptr}},
    {"pou", {"剖", nullptr}},
    {"pu", {"普", "铺", "扑", "谱", "朴", nullptr}},
    {"qi", {"起", "其", "期", "气", "器", "七"}},
    {"qia", {"卡", "恰", "掐", nullptr}},
    {"qian", {"前", "千", "签", "钱", "欠", "浅"}},
    {"qiang", {"强", "墙", "抢", "枪", nullptr}},
    {"qiao", {"敲", "桥", "巧", "悄", "瞧", nullptr}},
    {"qie", {"切", "且", nullptr}},
    {"qin", {"亲", "勤", "琴", "侵", nullptr}},
    {"qing", {"请", "清", "轻", "情", "青", "晴"}},
    {"qiong", {"穷", nullptr}},
    {"qiu", {"求", "球", "秋", nullptr}},
    {"qu", {"去", "区", "取", "趣", "曲", "驱"}},
    {"quan", {"全", "权", "圈", "劝", "泉", nullptr}},
    {"que", {"确", "缺", "却", nullptr}},
    {"qun", {"群", "裙", nullptr}},
    {"ran", {"然", "燃", "染", nullptr}},
    {"rang", {"让", "嚷", nullptr}},
    {"rao", {"绕", "扰", nullptr}},
    {"re", {"热", "惹", nullptr}},
    {"ren", {"人", "认", "任", "忍", "仁", nullptr}},
    {"reng", {"仍", "扔", nullptr}},
    {"ri", {"日", nullptr}},
    {"rong", {"容", "融", "荣", "绒", nullptr}},
    {"rou", {"肉", "柔", "揉", nullptr}},
    {"ru", {"如", "入", "乳", "辱", nullptr}},
    {"ruan", {"软", nullptr}},
    {"rui", {"锐", "瑞", nullptr}},
    {"run", {"润", nullptr}},
    {"ruo", {"若", "弱", nullptr}},
    {"sa", {"撒", "洒", nullptr}},
    {"sai", {"赛", "塞", nullptr}},
    {"san", {"三", "散", "伞", nullptr}},
    {"sang", {"丧", "嗓", nullptr}},
    {"sao", {"扫", "骚", "嫂", nullptr}},
    {"se", {"色", "涩", nullptr}},
    {"sen", {"森", nullptr}},
    {"seng", {"僧", nullptr}},
    {"sha", {"杀", "沙", "傻", "啥", nullptr}},
    {"shai", {"晒", "筛", nullptr}},
    {"shan", {"山", "删", "闪", "善", "扇", nullptr}},
    {"shang", {"上", "商", "伤", "赏", "尚", nullptr}},
    {"shao", {"少", "烧", "稍", "绍", "哨", nullptr}},
    {"she", {"设", "社", "射", "涉", "舍", "蛇"}},
    {"shei", {"谁", nullptr}},
    {"shen", {"什", "深", "身", "神", "审", "伸"}},
    {"sheng", {"生", "声", "升", "省", "胜", "剩"}},
    {"shi", {"是", "时", "十", "事", "使", "实"}},
    {"shou", {"手", "收", "受", "首", "守", "售"}},
    {"shu", {"数", "书", "输", "树", "属", "熟"}},
    {"shua", {"刷", "耍", nullptr}},
    {"shuai", {"帅", "摔", "甩", "率", nullptr}},
    {"shuan", {"栓", "拴", nullptr}},
    {"shuang", {"双", "爽", "霜", nullptr}},
    {"shui", {"水", "谁", "睡", "税", nullptr}},
    {"shun", {"顺", "瞬", nullptr}},
    {"shuo", {"说", "硕", nullptr}},
    {"si", {"四", "思", "死", "私", "丝", "似"}},
    {"song", {"送", "松", "宋", "颂", nullptr}},
    {"sou", {"搜", "艘", nullptr}},
    {"su", {"速", "素", "诉", "宿", "俗", "塑"}},
    {"suan", {"算", "酸", "蒜", nullptr}},
    {"sui", {"随", "虽", "岁", "碎", nullptr}},
    {"sun", {"损", "孙", "笋", nullptr}},
    {"suo", {"所", "锁", "缩", "索", nullptr}},
    {"ta", {"他", "她", "它", "踏", "塔", "塌"}},
    {"tai", {"太", "台", "态", "抬", "泰", nullptr}},
    {"tan", {"谈", "探", "弹", "坦", "碳", "摊"}},
    {"tang", {"糖", "躺", "汤", "堂", "烫", nullptr}},
    {"tao", {"套", "讨", "逃", "桃", "淘", nullptr}},
    {"te", {"特", nullptr}},
    {"teng", {"疼", "腾", nullptr}},
    {"ti", {"提", "体", "题", "替", "梯", "踢"}},
    {"tian", {"天", "添", "甜", "填", "田", nullptr}},
    {"tiao", {"条", "调", "跳", "挑", nullptr}},
    {"tie", {"贴", "铁", nullptr}},
    {"ting", {"听", "停", "挺", "庭", "厅", nullptr}},
    {"tong", {"同", "通", "统", "痛", "铜", "童"}},
    {"tou", {"头", "投", "透", "偷", nullptr}},
    {"tu", {"图", "突", "土", "途", "涂", "吐"}},
    {"tuan", {"团", nullptr}},
    {"tui", {"推", "退", "腿", nullptr}},
    {"tun", {"吞", "囤", nullptr}},
    {"tuo", {"拖", "脱", "托", "妥", "拓", nullptr}},
    {"wa", {"挖", "哇", "娃", "瓦", nullptr}},
    {"wai", {"外", "歪", nullptr}},
    {"wan", {"完", "万", "玩", "晚", "弯", "碗"}},
    {"wang", {"网", "往", "望", "忘", "王", "旺"}},
    {"wei", {"为", "位", "未", "微", "维", "围"}},
    {"wen", {"文", "问", "稳", "温", "闻", "吻"}},
    {"weng", {"翁", nullptr}},
    {"wo", {"我", "握", "卧", "窝", nullptr}},
    {"wu", {"无", "五", "物", "误", "务", "屋"}},
    {"xi", {"系", "西", "喜", "细", "习", "洗"}},
    {"xia", {"下", "夏", "吓", "狭", "霞", nullptr}},
    {"xian", {"现", "先", "显", "线", "限", "险"}},
    {"xiang", {"想", "向", "像", "项", "相", "香"}},
    {"xiao", {"小", "效", "笑", "消", "校", "晓"}},
    {"xie", {"写", "些", "谢", "协", "斜", "鞋"}},
    {"xin", {"新", "心", "信", "辛", "欣", nullptr}},
    {"xing", {"行", "性", "星", "型", "兴", "醒"}},
    {"xiong", {"兄", "熊", "胸", "雄", nullptr}},
    {"xiu", {"修", "休", "秀", "袖", nullptr}},
    {"xu", {"需", "许", "续", "序", "虚", "须"}},
    {"xuan", {"选", "旋", "宣", "悬", nullptr}},
    {"xue", {"学", "雪", "血", "削", nullptr}},
    {"xun", {"寻", "迅", "训", "询", "循", nullptr}},
    {"ya", {"压", "呀", "牙", "押", "亚", "鸭"}},
    {"yan", {"研", "严", "演", "眼", "验", "言"}},
    {"yang", {"样", "阳", "养", "扬", "洋", "央"}},
    {"yao", {"要", "药", "摇", "邀", "咬", "腰"}},
    {"ye", {"也", "业", "页", "夜", "野", "叶"}},
    {"yi", {"一", "以", "已", "意", "移", "易"}},
    {"yin", {"因", "音", "引", "印", "银", "隐"}},
    {"ying", {"应", "影", "硬", "英", "迎", "营"}},
    {"yo", {"哟", nullptr}},
    {"yong", {"用", "永", "拥", "勇", "涌", nullptr}},
    {"you", {"有", "又", "由", "游", "友", "优"}},
    {"yu", {"与", "于", "语", "预", "余", "雨"}},
    {"yuan", {"原", "元", "远", "圆", "源", "愿"}},
    {"yue", {"月", "越", "约", "阅", "乐", nullptr}},
    {"yun", {"运", "云", "允", "匀", "晕", nullptr}},
    {"za", {"杂", "砸", "咱", nullptr}},
    {"zai", {"在", "再", "载", "灾", nullptr}},
    {"zan", {"赞", "暂", "咱", nullptr}},
    {"zang", {"脏", "藏", "葬", nullptr}},
    {"zao", {"早", "造", "遭", "噪", "糟", nullptr}},
    {"ze", {"则", "责", "择", nullptr}},
    {"zei", {"贼", nullptr}},
    {"zen", {"怎", nullptr}},
    {"zeng", {"增", "曾", "赠", nullptr}},
    {"zha", {"扎", "炸", "渣", "眨", nullptr}},
    {"zhai", {"摘", "窄", "债", "宅", nullptr}},
    {"zhan", {"展", "占", "站", "战", "粘", "斩"}},
    {"zhang", {"张", "长", "章", "涨", "掌", "账"}},
    {"zhao", {"找", "照", "招", "着", "赵", "召"}},
    {"zhe", {"这", "着", "者", "折", "遮", nullptr}},
    {"zhen", {"真", "针", "震", "阵", "镇", "诊"}},
    {"zheng", {"正", "整", "政", "证", "争", "挣"}},
    {"zhi", {"只", "知", "直", "之", "指", "制"}},
    {"zhong", {"中", "重", "种", "终", "钟", "众"}},
    {"zhou", {"周", "州", "轴", "洲", "粥", nullptr}},
    {"zhu", {"主", "注", "住", "助", "逐", "祝"}},
    {"zhua", {"抓", nullptr}},
    {"zhuai", {"拽", nullptr}},
    {"zhuan", {"转", "专", "赚", "砖", nullptr}},
    {"zhuang", {"装", "状", "撞", "壮", "庄", nullptr}},
    {"zhui", {"追", "坠", nullptr}},
    {"zhun", {"准", nullptr}},
    {"zhuo", {"桌", "捉", "卓", "着", nullptr}},
    {"zi", {"字", "自", "子", "资", "紫", "姿"}},
    {"zong", {"总", "宗", "纵", "综", nullptr}},
    {"zou", {"走", "奏", nullptr}},
    {"zu", {"组", "足", "租", "族", "阻", nullptr}},
    {"zuan", {"钻", nullptr}},
    {"zui", {"最", "嘴", "罪", "醉", nullptr}},
    {"zun", {"尊", "遵", nullptr}},
    {"zuo", {"做", "作", "左", "坐", "座", "昨"}},
};

class PinyinEngine {
public:
    PinyinEngine() {
        for (const auto &e : kBuiltinLexicon) {
            std::vector<std::string> &vec = dict_[e.pinyin];
            for (int i = 0; i < 6 && e.candidates[i] != nullptr; ++i) {
                vec.emplace_back(e.candidates[i]);
            }
        }
    }

    static std::string normalizeInput(const std::string &raw) {
        std::string out;
        out.reserve(raw.size());
        for (unsigned char c : raw) {
            if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
            else if ((c >= 'a' && c <= 'z') || c == '\'') out.push_back(static_cast<char>(c));
        }
        return out;
    }

    // Greedy longest-match segmentation of continuous pinyin into valid syllables.
    std::vector<std::string> segment(const std::string &norm) const {
        std::vector<std::string> parts;
        size_t i = 0;
        const size_t n = norm.size();
        while (i < n) {
            if (norm[i] == '\'') {
                ++i;
                continue;
            }
            size_t bestLen = 0;
            const size_t maxL = std::min<size_t>(6u, n - i);
            for (size_t len = maxL; len >= 1; --len) {
                if (norm[i + len - 1] == '\'') continue;
                std::string sub = norm.substr(i, len);
                if (dict_.find(sub) != dict_.end()) {
                    bestLen = len;
                    break;
                }
            }
            if (bestLen == 0) {
                // Prefix fallback (incomplete syllable while typing)
                parts.push_back(norm.substr(i));
                break;
            }
            parts.push_back(norm.substr(i, bestLen));
            i += bestLen;
        }
        return parts;
    }

    // Returns ranked candidates for the current pinyin preedit string (maxCount capped).
    std::vector<std::string> query(const std::string &rawInput, size_t maxCount = 24) const {
        const std::string norm = normalizeInput(rawInput);
        std::vector<std::string> out;
        if (norm.empty()) return out;

        std::string stripped;
        stripped.reserve(norm.size());
        for (char c : norm) {
            if (c != '\'') stripped.push_back(c);
        }

        auto addUnique = [&](const std::string &s) {
            if (s.empty() || out.size() >= maxCount) return;
            for (const auto &ex : out) {
                if (ex == s) return;
            }
            out.push_back(s);
        };

        // 1. Exact phrase / syllable match (including user-learned boosts first).
        auto uIt = userBoost_.find(stripped);
        if (uIt != userBoost_.end()) {
            addUnique(uIt->second);
        }
        auto it = dict_.find(stripped);
        if (it != dict_.end()) {
            for (const auto &c : it->second) addUnique(c);
        }

        // 2. Composed multi-syllable candidate (e.g. "woai" -> "我爱").
        const std::vector<std::string> segs = segment(norm);
        if (segs.size() >= 2) {
            std::string composed;
            bool allMatched = true;
            for (const auto &seg : segs) {
                auto sit = dict_.find(seg);
                if (sit == dict_.end() || sit->second.empty()) {
                    allMatched = false;
                    break;
                }
                composed += sit->second[0];
            }
            if (allMatched) addUnique(composed);

            // Also offer top candidates of the first syllable so user can commit syllable-by-syllable.
            auto fit = dict_.find(segs[0]);
            if (fit != dict_.end()) {
                for (const auto &c : fit->second) addUnique(c);
            }
        }

        // 3. Prefix matches for partial typing (reserve 1 slot for raw Latin fallback).
        const size_t prefixLimit = (maxCount > 1u) ? (maxCount - 1u) : maxCount;
        if (out.size() < prefixLimit) {
            for (const auto &e : kBuiltinLexicon) {
                if (out.size() >= prefixLimit) break;
                const size_t plen = std::strlen(e.pinyin);
                if (plen > stripped.size() && std::strncmp(e.pinyin, stripped.c_str(), stripped.size()) == 0) {
                    if (e.candidates[0]) addUnique(e.candidates[0]);
                }
            }
        }

        // 4. Raw Latin fallback so typing English words in CN mode never gets stuck.
        addUnique(stripped);
        return out;
    }

    void recordCommit(const std::string &rawInput, const std::string &chosen) {
        const std::string norm = normalizeInput(rawInput);
        std::string stripped;
        for (char c : norm) {
            if (c != '\'') stripped.push_back(c);
        }
        if (!stripped.empty() && !chosen.empty()) {
            userBoost_[stripped] = chosen;
        }
    }

private:
    std::unordered_map<std::string, std::vector<std::string>> dict_;
    std::unordered_map<std::string, std::string> userBoost_;
};

}  // namespace tb321fupinyin
