# mini-mqtt

一个只使用 C++ 标准库和 Linux/POSIX 系统调用实现的 MQTT 3.1.1 最小服务端与客户端。

## 功能

- 服务端监听 TCP，默认端口 `1883`
- 服务端和客户端事件等待使用 Linux `epoll`
- 支持 MQTT 3.1.1 `CONNECT` / `CONNACK`
- 支持 QoS 0/1/2 `PUBLISH`
- 支持 QoS 0/1/2 `SUBSCRIBE` / `SUBACK`
- 支持 QoS 1 `PUBACK`
- 支持 QoS 2 `PUBREC` / `PUBREL` / `PUBCOMP`
- 支持内存版持久会话：`clean session = false` 时保留订阅和未完成 QoS 消息
- 支持内存版重传队列：服务端出站和客户端发布的 QoS 1/2 未确认消息会在 5 秒后带 `DUP` 重发
- 重传定时使用 Linux `timerfd`，挂到 `epoll` 中；没有待重传消息时不会周期性空转
- 客户端支持多条 in-flight 发布，按 `packet_id` 处理乱序 `PUBACK` / `PUBREC` / `PUBCOMP`
- 支持 `PINGREQ` / `PINGRESP`
- 支持 `DISCONNECT`
- 支持简单主题过滤：精确匹配、`+`、末尾 `#`

未实现磁盘持久化、认证、遗嘱消息、retained message 和 TLS。

## 构建

```sh
make
```

## 运行

启动服务端：

```sh
./mqtt_server 1883
```

订阅：

```sh
./mqtt_client sub 127.0.0.1 1883 'demo/#'
```

发布：

```sh
./mqtt_client pub 127.0.0.1 1883 demo/hello 'hello mqtt'
```

同一连接内批量发布多条消息：

```sh
./mqtt_client pubmulti 127.0.0.1 1883 demo/batch 1 one two three
```

使用 QoS 1：

```sh
./mqtt_client sub 127.0.0.1 1883 'demo/#' 1
./mqtt_client pub 127.0.0.1 1883 demo/hello 'hello qos1' 1
```

使用 QoS 2：

```sh
./mqtt_client sub 127.0.0.1 1883 'demo/#' 2
./mqtt_client pub 127.0.0.1 1883 demo/hello 'hello qos2' 2
```

使用持久会话。最后一个参数 `0` 表示 `clean session = false`，`stable-sub` 是固定客户端 ID：

```sh
./mqtt_client sub 127.0.0.1 1883 'persist/#' 1 stable-sub 0
```

断开这个订阅客户端后发布 QoS 1/2 消息：

```sh
./mqtt_client pub 127.0.0.1 1883 persist/one 'offline message' 1
```

再用同一个客户端 ID 重连，会收到离线期间排队的 QoS 消息：

```sh
./mqtt_client sub 127.0.0.1 1883 'persist/#' 1 stable-sub 0
```
