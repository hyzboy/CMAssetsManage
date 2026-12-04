
// MountTable —— asset_mount.toml 的保注释读写。设计说明见 MountTable.h 顶部。
#include "MountTable.h"

#include <hgl/asset/AssetSource.h>

#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/serialize/TomlCodec.h>
#include <hgl/type/Smart.h>
#include <hgl/utf.h>

namespace hgl
{
    namespace asset
    {
        namespace tools
        {
            namespace
            {
                /// 挂载表里已知的六个字段（与 `graph::AssetSourceMountConfig` 同步）
                constexpr const char *kKeyNames[6] =
                {
                    "name", "root", "build_index", "load_manifest", "save_manifest", "only_read"
                };

                AnsiString Narrow(const U8String &str)
                {
                    return AnsiString(reinterpret_cast<const char *>(str.c_str()), str.Length());
                }

                AnsiString Narrow(const OSString &str)
                {
                    return Narrow(ToU8String(str));
                }

                bool IsKnownKey(const AnsiString &key)
                {
                    for(int i = 0; i < 6; ++i)
                    {
                        if(key == AnsiString(kKeyNames[i]))
                            return true;
                    }

                    return false;
                }

                bool IsSpaceChar(char c)
                {
                    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
                }

                /// 跳过缩进后的内容起点
                int ContentStart(const char *s, int start, int end)
                {
                    int i = start;

                    while(i < end && (s[i] == ' ' || s[i] == '\t'))
                        ++i;

                    return i;
                }

                /// 去掉换行与尾随空白后的内容末端
                int ContentEnd(const char *s, int start, int end)
                {
                    int i = end;

                    while(i > start && IsSpaceChar(s[i-1]))
                        --i;

                    return i;
                }

                AnsiString Slice(const char *s, int start, int end)
                {
                    if(end <= start)
                        return AnsiString();

                    return AnsiString(s + start, end - start);
                }

                /// 该行是否是 `[[mount]]` 数组表头（容忍内部空格：`[[ mount ]]` 合法）
                bool IsMountHeader(const char *s, int start, int end)
                {
                    const int cs = ContentStart(s, start, end);
                    const int ce = ContentEnd(s, start, end);

                    if(ce - cs < 9)
                        return false;

                    int i = cs;

                    if(s[i] != '[' || s[i+1] != '[')
                        return false;

                    i += 2;

                    while(i < ce && (s[i] == ' ' || s[i] == '\t'))
                        ++i;

                    if(ce - i < 7)
                        return false;

                    if(!(s[i] == 'm' && s[i+1] == 'o' && s[i+2] == 'u'
                      && s[i+3] == 'n' && s[i+4] == 't'))
                        return false;

                    i += 5;

                    while(i < ce && (s[i] == ' ' || s[i] == '\t'))
                        ++i;

                    return (ce - i >= 2) && s[i] == ']' && s[i+1] == ']';
                }

                /// 该行是否是任意表头（`[x]` 或 `[[x]]`）
                bool IsAnyTableHeader(const char *s, int start, int end)
                {
                    const int cs = ContentStart(s, start, end);
                    const int ce = ContentEnd(s, start, end);

                    return (ce > cs) && s[cs] == '[';
                }

                /**
                 * 从 `key = value` 行里取键名，并输出 '=' 的位置；非键行返回 false。
                 *
                 * 只做「看得懂就认，看不懂就不认」：宁可漏判成注释行（原样保留），
                 * 也不能把一句散文当成键去改写。
                 */
                bool KeyOfLine(const char *s, int start, int end, AnsiString &out_key, int &out_eq)
                {
                    out_eq = -1;

                    if(!s || start >= end)
                        return false;

                    const int cs = ContentStart(s, start, end);
                    const int ce = ContentEnd(s, start, end);

                    if(cs >= ce || s[cs] == '#' || s[cs] == '[')
                        return false;

                    int eq = -1;

                    for(int i = cs; i < ce; ++i)
                    {
                        // '=' 之前出现 '#' ⇒ 是注释，不是键
                        if(s[i] == '#')
                            return false;

                        if(s[i] == '=')
                        {
                            eq = i;
                            break;
                        }
                    }

                    if(eq <= cs)
                        return false;

                    int ke = eq;

                    while(ke > cs && (s[ke-1] == ' ' || s[ke-1] == '\t'))
                        --ke;

                    for(int i = cs; i < ke; ++i)
                    {
                        const char c = s[i];

                        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                                     || (c >= '0' && c <= '9') || c == '_' || c == '-'
                                     || c == '.' || c == '"' || c == '\'';

                        if(!ok)
                            return false;
                    }

                    out_key = Slice(s, cs, ke);
                    out_eq = eq;

                    return true;
                }

                /// 值部分是否是「会跨行」的写法（多行字符串、跨行数组/表）
                bool ValueLooksMultiline(const char *s, int start, int end)
                {
                    const int vs = ContentStart(s, start, end);
                    const int ve = ContentEnd(s, start, end);

                    if(vs >= ve)
                        return true;            // `key =` 后什么都没有，必然续到下一行

                    if(s[vs] == '[' || s[vs] == '{')
                        return true;

                    if(ve - vs >= 3 && s[vs] == '"' && s[vs+1] == '"' && s[vs+2] == '"')
                        return true;

                    if(ve - vs >= 3 && s[vs] == '\'' && s[vs+1] == '\'' && s[vs+2] == '\'')
                        return true;

                    return (s[ve-1] == '[' || s[ve-1] == '{');
                }

                /// 块里每一行都是「注释 / 空行 / 单行键值 / 表头」才可安全重排
                bool BlockIsSafeToRewrite(const AnsiString &block)
                {
                    const char *s = block.c_str();
                    const int n = block.Length();

                    int i = 0;

                    while(i < n)
                    {
                        const int ls = i;
                        int le = i;

                        while(le < n && s[le] != '\n')
                            ++le;

                        if(le < n)
                            ++le;

                        const int cs = ContentStart(s, ls, le);
                        const int ce = ContentEnd(s, ls, le);

                        if(cs < ce && s[cs] != '#')
                        {
                            AnsiString key;
                            int eq = -1;

                            if(!KeyOfLine(s, ls, le, key, eq))
                            {
                                if(!IsAnyTableHeader(s, ls, le))
                                    return false;
                            }
                            else if(!IsKnownKey(key) && ValueLooksMultiline(s, eq + 1, le))
                            {
                                // 未知键的跨行值搬走就会接错行
                                return false;
                            }
                        }

                        i = le;
                    }

                    return true;
                }

                /// 检测文本用的是 CRLF 还是 LF，生成内容时跟随原文
                bool DetectCRLF(const AnsiString &text)
                {
                    const char *s = text.c_str();
                    const int n = text.Length();

                    for(int i = 0; i + 1 < n; ++i)
                    {
                        if(s[i] == '\r' && s[i+1] == '\n')
                            return true;
                    }

                    return false;
                }

                void AppendHex4(AnsiString &out, unsigned char c)
                {
                    static const char digits[16] = { '0','1','2','3','4','5','6','7',
                                                     '8','9','A','B','C','D','E','F' };

                    out += "\\u00";
                    out += AnsiString(&digits[(c >> 4) & 0xF], 1);
                    out += AnsiString(&digits[c & 0xF], 1);
                }

                /// TOML 基本字符串转义
                AnsiString QuoteTomlString(const AnsiString &raw)
                {
                    AnsiString out = "\"";

                    const char *s = raw.c_str();
                    const int n = raw.Length();

                    for(int i = 0; i < n; ++i)
                    {
                        const unsigned char c = static_cast<unsigned char>(s[i]);

                        switch(c)
                        {
                            case '"':  out += "\\\""; break;
                            case '\\': out += "\\\\"; break;
                            case '\t': out += "\\t";  break;
                            case '\r': out += "\\r";  break;
                            case '\n': out += "\\n";  break;
                            default:
                                if(c < 0x20 || c == 0x7F)
                                    AppendHex4(out, c);
                                else
                                    out += AnsiString(s + i, 1);
                                break;
                        }
                    }

                    return out + "\"";
                }

                /**
                 * 路径写进 TOML 时统一成正斜杠。
                 *
                 * Windows 反斜杠在 TOML 基本字符串里是转义符，逐字符转义会得到
                 * `E:\\ULRE\\res` 这种难看又易错的写法；而引擎的文件层与 Win32 API
                 * 都接受正斜杠，代价为零。
                 */
                AnsiString QuoteTomlPath(const OSString &path)
                {
                    AnsiString raw = Narrow(path);

                    for(int i = 0; i < raw.Length(); ++i)
                    {
                        if(raw[i] == '\\')
                            raw[i] = '/';
                    }

                    return QuoteTomlString(raw);
                }

                AnsiString BoolText(bool v)
                {
                    return v ? AnsiString("true") : AnsiString("false");
                }

                /// 生成一整块 `[[mount]]`。默认值不写，保持文件简短（与原文件风格一致）。
                AnsiString MakeBlock(const MountEntry &entry, const char *eol, int tail_blanks)
                {
                    AnsiString out;

                    out += "[[mount]]";  out += eol;
                    out += "name = ";    out += QuoteTomlString(entry.name); out += eol;
                    out += "root = ";    out += QuoteTomlPath(entry.root);   out += eol;

                    if(!entry.build_index)
                    {
                        out += "build_index = ";   out += BoolText(entry.build_index);   out += eol;
                    }

                    if(!entry.load_manifest)
                    {
                        out += "load_manifest = "; out += BoolText(entry.load_manifest); out += eol;
                    }

                    if(entry.save_manifest)
                    {
                        out += "save_manifest = "; out += BoolText(entry.save_manifest); out += eol;
                    }

                    if(!entry.only_read)
                    {
                        out += "only_read = ";     out += BoolText(entry.only_read);     out += eol;
                    }

                    for(int i = 0; i < tail_blanks; ++i)
                        out += eol;

                    return out;
                }

                /**
                 * 改写已有块：表头与注释行、空行、未知键行原样搬过来，六个已知键重新生成。
                 *
                 * 保住注释是有讲究的 —— 现网文件里「为什么关掉 load_manifest」这类说明
                 * 就写在字段旁边。这里只能做到「注释不丢」，位置统一成表头之后接字段、
                 * 再接保留行，做不到逐字段原位替换。
                 */
                // 找一行里「行内注释」的起点：引号内的 # 不算。没有则返回 -1。
                int InlineCommentStart(const char *s, int start, int end)
                {
                    bool in_string = false;
                    char quote = 0;

                    for(int i = start; i < end; ++i)
                    {
                        const char c = s[i];

                        if(in_string)
                        {
                            if((c == '\\') && (quote == '"'))
                            {
                                ++i;          // 跳过转义字符
                                continue;
                            }

                            if(c == quote)
                                in_string = false;

                            continue;
                        }

                        if(('"') == c)
                        {
                            in_string = true;
                            quote = '"';
                            continue;
                        }

                        if(('\'') == c)
                        {
                            in_string = true;
                            quote = '\'';
                            continue;
                        }

                        if(('#') == c)
                            return i;
                    }

                    return -1;
                }

                AnsiString RewriteBlock(const AnsiString &raw, const MountEntry &entry, const char *eol)
                {
                    const char *s = raw.c_str();
                    const int n = raw.Length();

                    AnsiString head;      // 表头行
                    AnsiString kept;      // 注释、空行、未知键行

                    // 已知键行会被新值整行替换，行内注释若一起丢掉，用户就看不出
                    // 「这行的注释本来在解释哪个开关」。先摘下来，写回时贴回同一键。
                    AnsiString cm_key[8];
                    AnsiString cm_text[8];
                    int cm_count = 0;

                    int i = 0;

                    while(i < n)
                    {
                        const int ls = i;
                        int le = i;

                        while(le < n && s[le] != '\n')
                            ++le;

                        if(le < n)
                            ++le;

                        const int cs = ContentStart(s, ls, le);
                        const int ce = ContentEnd(s, ls, le);

                        if(head.IsEmpty() && cs < ce && s[cs] == '[')
                        {
                            head = Slice(s, ls, le);
                            i = le;
                            continue;
                        }

                        AnsiString key;
                        int eq = -1;

                        if(KeyOfLine(s, ls, le, key, eq) && IsKnownKey(key))
                        {
                            const int hash = InlineCommentStart(s, ls, le);

                            if((hash >= 0) && (cm_count < 8))
                            {
                                const int te = ContentEnd(s, hash, le);

                                if(te > hash)
                                {
                                    cm_key[cm_count]  = key;
                                    cm_text[cm_count] = Slice(s, hash, te);
                                    ++cm_count;
                                }
                            }

                            i = le;       // 已知键：由新值接管
                            continue;
                        }

                        kept += Slice(s, ls, le);

                        i = le;
                    }

                    if(head.IsEmpty())
                    {
                        head = "[[mount]]";
                        head += eol;
                    }

                    AnsiString fields;

                    auto Field = [&](const char *name, const AnsiString &value)
                    {
                        fields += AnsiString(name);
                        fields += AnsiString(" = ");
                        fields += value;

                        const AnsiString want(name);

                        for(int k = 0; k < cm_count; ++k)
                        {
                            if(cm_key[k] == want)
                            {
                                fields += AnsiString("   ");
                                fields += cm_text[k];
                                break;
                            }
                        }

                        fields += AnsiString(eol);
                    };

                    // 改写路径显式写出全部六个字段：这块的注释可能正解释着某个开关，
                    // 省略默认值会让「注释说关了、文件里却找不到那一行」。
                    Field("name",          QuoteTomlString(entry.name));
                    Field("root",          QuoteTomlPath(entry.root));
                    Field("build_index",   BoolText(entry.build_index));
                    Field("load_manifest", BoolText(entry.load_manifest));
                    Field("save_manifest", BoolText(entry.save_manifest));
                    Field("only_read",     BoolText(entry.only_read));

                    AnsiString out;

                    out += head;
                    out += fields;
                    out += kept;

                    return out;
                }

                AnsiString ReadWholeFile(const OSString &path, AnsiString *out_error)
                {
                    io::OpenFileInputStream opener(path);

                    if(!opener)
                    {
                        if(out_error)
                            *out_error = "mount table: cannot open file";

                        return AnsiString();
                    }

                    const int64 size = opener->GetSize();

                    if(size <= 0)
                    {
                        if(out_error)
                            *out_error = "mount table: file is empty";

                        return AnsiString();
                    }

                    if(size > (int64)16 * 1024 * 1024)
                    {
                        if(out_error)
                            *out_error = "mount table: file too large";

                        return AnsiString();
                    }

                    AutoDeleteArray<char> buffer;

                    if(!buffer.alloc(static_cast<size_t>(size) + 1))
                    {
                        if(out_error)
                            *out_error = "mount table: out of memory";

                        return AnsiString();
                    }

                    if(opener->Read(buffer.data(), size) != size)
                    {
                        if(out_error)
                            *out_error = "mount table: read failed";

                        return AnsiString();
                    }

                    buffer[static_cast<size_t>(size)] = 0;

                    return AnsiString(buffer.data(), static_cast<int>(size));
                }

                /**
                 * 按行切出每个 `[[mount]]` 块的原文。
                 *
                 * `out_mount_start` 是首个块表头的字符下标（没有则为 -1）；
                 * `out_tail_start` 是挂载块之后第一个别的表头的下标（没有则为 -1），
                 * 那之后的内容一律按原文保留 —— 工具不该顺手搬走与己无关的表。
                 */
                void SplitMountBlocks(const AnsiString &text, ManagedArray<AnsiString> &out_blocks,
                                      int &out_mount_start, int &out_tail_start)
                {
                    const char *s = text.c_str();
                    const int n = text.Length();

                    int block_start = -1;
                    int block_end   = -1;

                    out_mount_start = -1;
                    out_tail_start  = -1;

                    int i = 0;

                    while(i < n)
                    {
                        const int ls = i;
                        int le = i;

                        while(le < n && s[le] != '\n')
                            ++le;

                        if(le < n)
                            ++le;

                        if(IsMountHeader(s, ls, le))
                        {
                            if(block_start >= 0)
                                out_blocks.Add(new AnsiString(Slice(s, block_start, block_end)));

                            if(out_mount_start < 0)
                                out_mount_start = ls;

                            block_start = ls;
                            block_end   = le;
                        }
                        else if(block_start >= 0 && IsAnyTableHeader(s, ls, le))
                        {
                            out_blocks.Add(new AnsiString(Slice(s, block_start, block_end)));
                            block_start  = -1;
                            out_tail_start = ls;
                            break;
                        }
                        else if(block_start >= 0)
                        {
                            block_end = le;
                        }

                        i = le;
                    }

                    if(block_start >= 0)
                        out_blocks.Add(new AnsiString(Slice(s, block_start, block_end)));
                }
            }//anonymous namespace

            // ── MountTable ──────────────────────────────────────────────────

            const AnsiString &MountTable::DefaultHeader()
            {
                static AnsiString header;

                if(header.IsEmpty())
                {
                    header =
"# ── 资产包裹挂载配置 ──────────────────────────────────────────────────────\n"
"# 应用框架启动时（AppFramework::Init）读取本文件，把每个 [[mount]] 条目登记为\n"
"# `pack(<name>)` 资产来源。此后所有资产引用统一写成：\n"
"#\n"
"#     pack(<name>):<包内路径>          例：pack(res):image/lena.Tex2D\n"
"#     pack(<name>):id:<32 hex>         身份寻址（需清单/索引）\n"
"#\n"
"# 字段说明：\n"
"#   name          挂载名（必填，对应 pack(<name>)）\n"
"#   root          目录根（必填，相对当前工作目录或绝对路径）\n"
"#   build_index   扫描建索引（可选，默认 true；关掉等于退回按路径摸文件）\n"
"#   load_manifest 挂载前读 <root>/.asset_manifest.toml（可选，默认 true）\n"
"#   save_manifest 对拍不一致时回写清单（可选，默认 false；只应离线做）\n"
"#   only_read     只读挂载（可选，默认 true；false 才允许运行期写回）\n"
"#\n"
"# 注意：apk / ext / data 是平台保留挂载名，由框架按 URI 自动挂载，不要写进本表。\n";
                }

                return header;
            }

            bool MountTable::Load(const OSString &path, AnsiString *out_error)
            {
                const AnsiString text = ReadWholeFile(path, out_error);

                file_path = path;

                if(text.IsEmpty())
                {
                    // 读不到内容时必须把旧条目一起清掉，否则界面上会留着上一次
                    // 成功加载的表，而 rewritable=false 又让「保存」变成静默失败。
                    records.Clear();
                    prologue.Clear();
                    epilogue.Clear();
                    note.Clear();
                    dirty_     = false;
                    rewritable = false;
                    return false;
                }

                return LoadFromText(path, text, out_error);
            }

            bool MountTable::LoadFromText(const OSString &path, const AnsiString &text,
                                          AnsiString *out_error)
            {
                if(out_error)
                    out_error->Clear();

                records.Clear();

                file_path  = path;
                rewritable = false;
                dirty_     = false;

                prologue.Clear();
                epilogue.Clear();
                note.Clear();

                int mount_start = -1;
                int tail_start  = -1;

                ManagedArray<AnsiString> blocks;

                SplitMountBlocks(text, blocks, mount_start, tail_start);

                if(mount_start < 0)
                {
                    // 一个 [[mount]] 都没有：整份文件都是头注释，追加条目即可
                    prologue   = text;
                    rewritable = true;
                    note       = "no [[mount]] entry yet";
                }
                else
                {
                    prologue = Slice(text.c_str(), 0, mount_start);

                    if(tail_start >= 0)
                    {
                        epilogue = Slice(text.c_str(), tail_start, text.Length());
                        note = "other TOML tables follow the [[mount]] blocks (kept verbatim)";
                    }
                }

                // ── TOML 解析拿权威值 ───────────────────────────────────────
                serialize::Value root;
                serialize::TomlParseError parse_error;

                if(!serialize::FromTomlText(text.c_str(), static_cast<size_t>(text.Length()),
                                           root, &parse_error))
                {
                    if(out_error)
                        *out_error = "mount table: parse failed: " + parse_error.Format();

                    return false;
                }

                const serialize::Value *mounts = root.FindFieldExact("mount");
                int count = 0;

                if(mounts)
                {
                    if(!mounts->IsArray())
                    {
                        if(out_error)
                            *out_error = "mount table: 'mount' is not an array";

                        return false;
                    }

                    count = mounts->GetElementCount();
                }

                if(count != blocks.GetCount())
                {
                    // 结构对不上就别自作聪明：逐条配对可能把注释挂到错误的条目上。
                    // 保留原文不重写，让 Save 拒绝，人工编辑兜底。
                    prologue   = text;
                    epilogue.Clear();
                    rewritable = false;

                    AnsiString detail;

                    detail += "raw block count ";
                    detail += AnsiString::numberOf(blocks.GetCount());
                    detail += " != parsed entry count ";
                    detail += AnsiString::numberOf(count);

                    note = detail;

                    if(out_error)
                        *out_error = "mount table: " + detail;

                    return false;
                }

                rewritable = true;

                for(int k = 0; k < count; ++k)
                {
                    const serialize::Value *item = mounts->GetElement(k);

                    if(!item || !item->IsTable())
                        continue;

                    MountRecord *rec = records.Create();

                    rec->raw = *blocks[k];

                    const serialize::Value *v = item->FindFieldExact("name");

                    if(v && v->IsString())
                        rec->entry.name = Narrow(v->GetString());

                    v = item->FindFieldExact("root");

                    if(v && v->IsString())
                        rec->entry.root = ToOSString(v->GetString());

                    bool flag;

                    v = item->FindFieldExact("build_index");
                    if(v && v->GetBool(flag))
                        rec->entry.build_index = flag;

                    v = item->FindFieldExact("load_manifest");
                    if(v && v->GetBool(flag))
                        rec->entry.load_manifest = flag;

                    v = item->FindFieldExact("save_manifest");
                    if(v && v->GetBool(flag))
                        rec->entry.save_manifest = flag;

                    v = item->FindFieldExact("only_read");
                    if(v && v->GetBool(flag))
                        rec->entry.only_read = flag;

                    if(rec->entry.name.IsEmpty() || rec->entry.root.IsEmpty())
                    {
                        // 引擎侧对这种条目是「跳过并告警」。工具层留着它：删掉别人的
                        // 配置比保留一条坏配置责任大得多。
                        rec->locked = true;

                        if(!note.IsEmpty())
                            note += "; ";

                        note += "entry #" + AnsiString::numberOf(k + 1) + " lacks name/root";
                        continue;
                    }

                    if(!BlockIsSafeToRewrite(rec->raw))
                    {
                        rec->locked = true;

                        if(!note.IsEmpty())
                            note += "; ";

                        note += "<" + rec->entry.name
                             + "> block contains syntax this tool cannot rewrite";
                    }
                }

                return true;
            }

            void MountTable::ResetNew(const OSString &path)
            {
                records.Clear();

                file_path  = path;
                prologue   = DefaultHeader();
                epilogue.Clear();
                note.Clear();
                rewritable = true;
                dirty_     = false;
            }

            MountRecord *MountTable::Get(int index)
            {
                return (index >= 0 && index < records.GetCount()) ? records[index] : nullptr;
            }

            const MountRecord *MountTable::Get(int index) const
            {
                return const_cast<MountTable *>(this)->Get(index);
            }

            MountRecord *MountTable::Find(const AnsiString &name)
            {
                if(name.IsEmpty())
                    return nullptr;

                for(int i = 0; i < records.GetCount(); ++i)
                {
                    if(records[i]->entry.name == name)
                        return records[i];
                }

                return nullptr;
            }

            const MountRecord *MountTable::Find(const AnsiString &name) const
            {
                return const_cast<MountTable *>(this)->Find(name);
            }

            bool MountTable::IsReservedName(const AnsiString &name)
            {
                return IsReservedMountName(name);
            }

            bool MountTable::Validate(const MountEntry &entry, const MountTable *self,
                                      AnsiString &out_error)
            {
                if(entry.name.IsEmpty())
                {
                    out_error = "mount name is empty";
                    return false;
                }

                if(entry.name.Length() > 64)
                {
                    out_error = "mount name too long (max 64): " + entry.name;
                    return false;
                }

                for(int i = 0; i < entry.name.Length(); ++i)
                {
                    const unsigned char c = static_cast<unsigned char>(entry.name[i]);

                    // 挂载名会出现在 URI 里，这些字符都会改变解析结果
                    if(c <= 0x20 || c >= 0x7F)
                    {
                        out_error = "mount name must be printable ASCII without spaces: "
                                 + entry.name;
                        return false;
                    }

                    if(c == '[' || c == ']' || c == '=' || c == '"' || c == '\''
                       || c == '#' || c == ':' || c == '/' || c == '\\')
                    {
                        out_error = "mount name contains an illegal character: " + entry.name;
                        return false;
                    }
                }

                if(IsReservedName(entry.name))
                {
                    out_error = "mount name is reserved for platform sources: " + entry.name;
                    return false;
                }

                if(entry.root.IsEmpty())
                {
                    out_error = "mount root is empty for pack: " + entry.name;
                    return false;
                }

                if(self && self->Find(entry.name))
                {
                    out_error = "mount name already exists: " + entry.name;
                    return false;
                }

                return true;
            }

            bool MountTable::Add(const MountEntry &entry, AnsiString *out_error)
            {
                AnsiString why;

                if(!Validate(entry, this, why))
                {
                    if(out_error)
                        *out_error = why;

                    return false;
                }

                if(!rewritable)
                {
                    if(out_error)
                        *out_error = "mount table: file structure not safe to rewrite";

                    return false;
                }

                MountRecord *rec = records.Create();

                rec->entry    = entry;
                rec->modified = false;
                rec->locked   = false;

                // 新建条目没有原文可依，直接生成整块；与下一条之间留一个空行
                rec->raw = MakeBlock(entry, DetectCRLF(prologue + epilogue) ? "\r\n" : "\n", 1);

                dirty_ = true;

                return true;
            }

            bool MountTable::Modify(const AnsiString &name, const MountEntry &entry,
                                    AnsiString *out_error)
            {
                if(!rewritable)
                {
                    if(out_error)
                        *out_error = "mount table: file structure not safe to rewrite";

                    return false;
                }

                AnsiString why;

                if(!Validate(entry, nullptr, why))
                {
                    if(out_error)
                        *out_error = why;

                    return false;
                }

                MountRecord *rec = Find(name);

                if(!rec)
                {
                    if(out_error)
                        *out_error = "no such mount entry: " + name;

                    return false;
                }

                if(rec->locked)
                {
                    if(out_error)
                        *out_error = "entry text cannot be rewritten safely: " + name;

                    return false;
                }

                // 改名时防与其它条目撞名
                if(!(entry.name == name))
                {
                    MountRecord *dup = Find(entry.name);

                    if(dup && dup != rec)
                    {
                        if(out_error)
                            *out_error = "mount name already exists: " + entry.name;

                        return false;
                    }
                }

                rec->entry    = entry;
                rec->modified = true;

                dirty_ = true;

                return true;
            }

            bool MountTable::Remove(const AnsiString &name)
            {
                for(int i = 0; i < records.GetCount(); ++i)
                {
                    if(records[i]->entry.name == name)
                    {
                        records.DeleteAt(i);
                        dirty_ = true;
                        return true;
                    }
                }

                return false;
            }

            bool MountTable::BuildText(AnsiString &out_text) const
            {
                if(!rewritable)
                    return false;

                const char *eol = DetectCRLF(prologue + epilogue) ? "\r\n" : "\n";

                AnsiString body;

                for(int i = 0; i < records.GetCount(); ++i)
                {
                    const MountRecord *rec = records[i];

                    if(!rec->modified && !rec->raw.IsEmpty())
                    {
                        body += rec->raw;
                        continue;
                    }

                    if(rec->raw.IsEmpty())
                    {
                        body += MakeBlock(rec->entry, eol, 1);
                        continue;
                    }

                    if(!BlockIsSafeToRewrite(rec->raw))
                        return false;   // Modify() 已拦住 locked 记录；这里是最后一道闸

                    body += RewriteBlock(rec->raw, rec->entry, eol);
                }

                out_text = prologue;

                if(!body.IsEmpty())
                {
                    if(out_text.IsEmpty())
                        out_text += DefaultHeader();

                    // 头注释与首个 [[mount]] 之间不该贴着
                    if(out_text[out_text.Length() - 1] != '\n')
                        out_text += eol;
                }

                out_text += body;
                out_text += epilogue;

                return true;
            }

            bool MountTable::Save(AnsiString *out_error)
            {
                if(out_error)
                    out_error->Clear();

                if(file_path.IsEmpty())
                {
                    if(out_error)
                        *out_error = "mount table: no file path";

                    return false;
                }

                if(!rewritable)
                {
                    if(out_error)
                        *out_error = "mount table: file structure not safe to rewrite";

                    return false;
                }

                AnsiString text;

                if(!BuildText(text))
                {
                    if(out_error)
                        *out_error = "mount table: build failed";

                    return false;
                }

                // 先写临时文件再改名（与清单同一个理由）：半截挂载表会让下一次启动
                // 少挂几个包，而那看起来像「资源丢了」。
                const OSString tmp = file_path + OS_TEXT(".tmp");

                if(filesystem::SaveMemoryToFile(tmp, text.c_str(), text.Length()) <= 0)
                {
                    if(out_error)
                        *out_error = "mount table: temp write failed";

                    return false;
                }

                filesystem::FileDelete(file_path);

                // FileRename(newname, oldname)：第一个参数是目标名（CMCore 的注释写反了，
                // 实现是 MoveFileW(oldname, newname)）。
                if(!filesystem::FileRename(file_path, tmp))
                {
                    // 此刻原文件已被删掉，绝不能连临时文件一起删 —— 留下它就是留下全部内容。
                    if(out_error)
                        *out_error = "mount table: rename failed, new text kept in " + Narrow(tmp);

                    GLogError(u8"挂载表改名失败，新内容保留在临时文件：%s", Narrow(tmp).c_str());

                    return false;
                }

                // 落盘成功：把新文本重新切成块，这轮改写痕迹转成「原文」，
                // 后续编辑继续保注释
                RebaseToText(text);

                dirty_ = false;

                GLogInfo(u8"挂载表已保存：%s（%d 条）", Narrow(file_path).c_str(),
                         records.GetCount());

                return true;
            }

            void MountTable::RebaseToText(const AnsiString &text)
            {
                int mount_start = -1;
                int tail_start  = -1;

                ManagedArray<AnsiString> blocks;

                SplitMountBlocks(text, blocks, mount_start, tail_start);

                if(blocks.GetCount() != records.GetCount())
                    return;   // 落盘结果与内存对不上（几乎不可能）：留给下次 Load

                for(int k = 0; k < records.GetCount(); ++k)
                {
                    records[k]->raw      = *blocks[k];
                    records[k]->modified = false;
                    records[k]->locked   = !BlockIsSafeToRewrite(records[k]->raw);
                }
            }

        }//namespace tools
    }//namespace asset
}//namespace hgl
