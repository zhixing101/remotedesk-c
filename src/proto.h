/* RemoteDesk 线路协议常量。
 *
 * 所有 UDP 包都以 4 字节头开始：'R' 'D' 版本 类型
 *
 * 1) 与配对服务器之间（明文，只含设备码和 IP 地址，不含任何画面/键盘数据）
 *    R_REG      被控端 -> 服务器 ：设备码[9] 令牌[32] n 本地地址*n(ip4+port)
 *    R_REG_OK   服务器 -> 被控端 ：公网地址(ip4+port)
 *    R_REG_ERR  服务器 -> 被控端 ：错误码(1=设备码被占用)
 *    R_CONN     控制端 -> 服务器 ：设备码[9] 会话随机数[16] n 本地地址*n
 *    R_PEER     服务器 -> 双方   ：会话随机数[16] 对方角色 对方公网地址 n 对方本地地址*n
 *    R_CONN_ERR 服务器 -> 控制端 ：会话随机数[16] 错误码(1=不在线 2=过于频繁)
 *
 * 2) 双方之间（P2P 直连）
 *    P_PUNCH     打洞包          ：会话随机数[16]
 *    P_PUNCH_ACK 被控端应答      ：会话随机数[16] 被控端随机数[16]
 *    P_HS1  控制端 -> 被控端      ：会话随机数[16] Ya[32]            (CPace 口令认证密钥交换)
 *    P_HS2  被控端 -> 控制端      ：会话随机数[16] n {Yb[32] 确认码[16]}*n   (n=可接受的密码个数)
 *    P_HS3  控制端 -> 被控端      ：会话随机数[16] 序号 确认码[16]
 *    P_HS_FAIL 被控端 -> 控制端   ：会话随机数[16] 原因
 *    P_DATA 双向（已加密）        ：计数器[8] 密文 MAC[16]   (内容是 KCP 可靠传输报文)
 *
 * 3) KCP 可靠流内的应用消息：长度[4] 类型[1] 内容
 */
#ifndef RD_PROTO_H
#define RD_PROTO_H

#define RD_PVER 2
#define RD_DEFAULT_SERVER_PORT 21116
#define RD_DEFAULT_P2P_PORT 21118
#define RD_MAX_LOCAL 4
#define RD_MAX_PKT 1500
#define RD_KCP_MTU 1200

enum {
    R_REG = 1, R_REG_OK, R_REG_ERR, R_CONN, R_PEER, R_CONN_ERR,
    P_PUNCH = 20, P_PUNCH_ACK, P_HS1, P_HS2, P_HS3, P_HS_FAIL,
    P_DATA = 30
};

enum { ROLE_VIEWER = 1, ROLE_HOST = 2 };

enum { HSF_BADPW = 1, HSF_LOCKED = 2, HSF_DISABLED = 3, HSF_FULL = 4, HSF_BUSY = 5 };

enum {
    M_INFO = 1,     /* 被控端 -> 控制端：系统 显示器列表 主机名 */
    M_VINFO,        /* 控制端 -> 被控端：系统 主机名 */
    M_FRAME,        /* 画面：宽 高 n {x y 长度 JPEG}*n */
    M_ACK,          /* 控制端已处理一帧（流控） */
    M_MOUSE,        /* 类型 按键 x y dx dy */
    M_KEY,          /* 虚拟键码 按下 */
    M_CLIP,         /* 剪贴板 UTF-8 文本 */
    M_SETTINGS,     /* 画质 显示器 Ctrl/Cmd互换 剪贴板 */
    M_PING,
    M_BYE
};

enum { MOUSE_MOVE = 0, MOUSE_DOWN, MOUSE_UP, MOUSE_WHEEL };
enum { BTN_LEFT = 0, BTN_RIGHT, BTN_MIDDLE };
enum { OS_WIN = 1, OS_MAC = 2, OS_LINUX = 3 };

#endif
