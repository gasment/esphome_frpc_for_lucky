esphome_frpc_for_lucky
一个针对lucky内置frps开发的esp32 esphome frpc实现，带web可实时设置连接参数

# ESPHome frpc for lucky组件

## 一、项目概述

### 项目介绍

- `esphome_frpc_for_lucky` 是一个 ESPHome专用外部组件，让 ESP32 设备作为 frp 客户端（frpc）接入[lucky](https://lucky666.cn/)自带的frp服务端（frps），把esphome设备上的本地服务（ESPHome API、OTA、Web 等）通过公网代理端口暴露出去。
- 接入公网frps的esphome节点，相当于取得了公网ip，通过特定端口，可由任意HA连接，不论是大内网还是~~大非洲，~~ 常见应用场景：将外网esphome设备接入家里的HA

### 项目优势

- 较为轻量化的组件实现，无需psram即可运行，小内存友好
- 设备所在网络无需部署任何穿透工具，esp32端只需要有网络连接即可（服务器可达）
- 组件自带web控制台，带登录验证，支持运行时修改连接信息与代理项目，可随时修改，实时应用，无需重新ota固件，配置失败自动回滚，防止设备失联
- 支持TLS加密通讯，支持esp32端2次ip转发

### 设备兼容性

- ESP32 全系按架构自动适配；
- 仅支持 esp-idf 框架（Arduino 不适用，因为依赖 ESP-IDF TLS1.3/mbedTLS 配置）；
- 实测平台：

  1. ESP32-C3（RISC-V、无 PSRAM）: 启动后空闲内存heap剩余100kb左右
  2. ESP32-S3（Xtensa、8MB PSRAM）： 动后空闲内存heap剩余160KB左右
  3. web控制台打开时，额外消耗20-30KB heap
  4. 每条活动链接消耗10~20KB heap

### 功能限制

- 目前只支持token验证和tcp代理，tcp代理上限为4个

### 性能表现

- TLS加密传输时，代理转发速率峰值500+Kbps(折合60+KB/s）~~天翼3G上网太快啦~~
- 以上速率设置基于平衡性能与系统开销，60+KB/s对api使用来说绰绰有余，远程ota速度也可接受

### 使用条件

- 目前仅对接lucky frp模块（frp 0.66协议），在lucky v2.27.2上测试通过，其他frp服务端自行测试，此项目不做支持
- 需要拥有公网IP的设备一台，安装并运行lucky v2.27.2版本（版本支持度不确定，其他版本自行测试）
- DNS域名可选，可提高使用体验

### 安全提醒

- 连接代理的epshome节点，其端口直接暴露到公网，必须做好端口安全配置！

## 二、与固件配置

### substitutions配置

- `substitutions`组件可以简化和集中管理一些经常修改的配置：  

  ```yaml
  substitutions:
    project_name: "s3-dev-frpc-test"   #设备名,一般为小写字母+非特殊符号
    friendly_name: "s3-Frpc组件测试"    #设备别名,随意
    wifi_ssid: "mywifi"   			#wifi名称
    wifi_password: "12345678"        #wifi密码
    user: "admin"                  #用户名，可统一设置esphome自带web和frpc web
    password: "114514jskjIICI"		#密码，可统一设置esphome自带web和frpc web，务必足够复杂
    ota_port: "50001"                #ota端口，用于esphome cli的ota,不能使用默认的3232
    api_port: "50002"                #api端口，用于HA与esphome cli logs连接,不能使用默认的6053
    esphome_web_port: "50003"			#esphome自带web的端口，不能使用默认的80
    frpc_web_port: "50004"			#frpc组件的web端口
    api_ota_key: "hIYc9xS2tmdXRgkyMdEahA5iTpXen99Se9/xB8+mEz0="   #base64密钥，用于api连接加密
    ntp_server: "ntp.aliyun.com"         #时间服务器，frpc必须使用真实时间
  ```

	- 4个端口配置，尽量使用5位数端口，并且做好不同esphome节点的端口分配管理，端口是区分不同设备的唯一方式

	- base64密钥可以在网上找个生成器，或使用ephome官方的生成器：https://esphome.io/components/api/#configuration-variables

	- ntp服务器可选任意公共ntp服务器

### SDK配置

- 启用`MBEDTLS`的动态缓存，有利于内存占用优化  

  ```yaml
  esp32:
    framework:
      type: esp-idf
      sdkconfig_options:
        CONFIG_MBEDTLS_DYNAMIC_BUFFER: y
  ```

### psram配置

- 如你的设备存在psram(S3、P4等），可以开启psram，分担内存压力,下面是S3示例

  ```yaml
  psram:
    mode: octal
    speed: 80MHz
  ```

‍

### API、OTA、web_server配置

- 安全考虑，必须配置api port与encryption key，使用substitutions变量

  ```yaml
  api:
    reboot_timeout: 0s
    encryption:
      key: ${api_ota_key}
    port: ${api_port}
  ```

- 安全考虑，必须配置OTA port与password，使用substitutions变量

  ```yaml
  ota:
    - platform: esphome
      password: ${api_ota_key}
      port: ${ota_port}
  ```

- 安全考虑，必须配置web_server登录验证，使用substitutions变量

  ```yaml
  web_server:
    include_internal: true
    port: ${esphome_web_port}
    auth:
      type: basic
      username: ${user}
      password: ${password}
  ```

### TIME配置

- frp代理依赖真实时间，需要为设备同步时间  

  ```yaml
  time:
    - platform: sntp  #时间组件
      id: sys_time
      timezone: Asia/Shanghai
      servers:
        - ${ntp_server}
  ```

‍

### Debug配置（可选）

- 启用debug传感器，方便观察内存问题，留意Heap Min Free的值，如果降到10KB以内，可能会出现系统崩溃问题

  ```yaml
  debug:
    update_interval: 5s

  sensor:
    - platform: debug
      free:
        name: "Heap Free"
        unit_of_measurement: "KB"
        accuracy_decimals: 1
        filters:
          - multiply: 0.0009765625
      min_free:
        name: "Heap Min Free"
        unit_of_measurement: "KB"
        accuracy_decimals: 1
        filters:
          - multiply: 0.0009765625
  ```

‍

### FRPC配置

- 引入外部组件

  ```yaml
  external_components:
    - source:
        type: git
        url: https://github.com/xxxxxxxxx   #替换真实仓库地址
        ref: main
      components: [ frpc]
      refresh: always
  ```

- 主体配置（部分参数使用substitutions变量）

  ```yaml
  frpc:
    web_port: ${frpc_web_port}
    web_username: ${user}
    web_password: ${password}
    #use_psram: true      #带有psram的设备可开启
    connection_status:
      name: "FRPC Status"
      device_class: connectivity
      id: frpc_connection_status
    connection_duration:
      name: "FRPC Uptime"
      id: frpc_connection_duration
  ```

- 辅助配置（可选），用于显示你配置的端口，做备忘功能

  ```yaml
  text_sensor:
    - platform: template
      name: "Port API"
      entity_category: "diagnostic"
      icon: "mdi:web"
      lambda: |-
        return "${api_port}";

    - platform: template
      name: "Port Web"
      entity_category: "diagnostic"
      icon: "mdi:web"
      lambda: |-
        return "${esphome_web_port}";

    - platform: template
      name: "Port OTA"
      entity_category: "diagnostic"
      icon: "mdi:web"
      lambda: |-
        return "${ota_port}";

    - platform: template
      name: "Port FRPC"
      entity_category: "diagnostic"
      icon: "mdi:web"
      lambda: |-
        return "${frpc_web_port}";
  ```

### ⚠️以上并非固件全部配置，需要自行完善其他基础配置，同字段配置使用上方的示例做替换，完成编辑后，编译并刷写你的固件

## 三、FRP设置

### 防火墙设置

- 服务器这里以阿里轻量云为例，默认你已有一个正常运行的lucky服务端,家庭公网环境也一样，在路由器上做好对应的端口转发即可

1. 进入服务器控制台的防火墙选项，以最小化端口需求为例，需要一个frps监听端口，以及一段esphome设备转发端口
2. frps监听端口，这里使用了60530，tcp模式  
   ​<img width="468" height="337" alt="image-20260818202540-6pdashp" src="https://github.com/user-attachments/assets/287fbc98-d2d9-48f0-a79d-260fbd0ab9e2" />

3. esphome节点转发端口，直接预留一段，就不用每次添加节点都去逐个开放防火墙。这里分配了50000-51000的端口，共1000个，足够250个节点使用  
  <img width="476" height="342" alt="image-20260818202655-ou8lbw0" src="https://github.com/user-attachments/assets/00c7b16c-5809-447e-a2ca-ca0d4daaf0f9" />


‍

### Lucky Frps设置

- 避免你踩坑或触发未知bug，我建议来按着的示列来，不要发挥能动性

1. 进入内网穿透->FRP模块（万吉版本才有），添加一个实例  
   ​<img width="424" height="52" alt="image-20260818202957-2jf427p" src="https://github.com/user-attachments/assets/a3dd7c2b-834d-4238-88fb-4f7c5b376d80" />

2. 类型选择服务端，绑定端口为刚才防火墙开放的60530端口，Token随便敲一些字母数字乱码，足够长足够复杂才行  
   <img width="537" height="368" alt="image-20260818203313-4trcwo8" src="https://github.com/user-attachments/assets/430f7fa7-fe86-4a54-a1fb-0e224b5bb219" />

3. 开启TCP多路复用  
   ​<img width="480" height="120" alt="image-20260818203434-tc51rch" src="https://github.com/user-attachments/assets/05a2cf5e-23f6-410d-ba57-542f1a2871d8" />


4. 开启仅允许TLS连接  
   <img width="440" height="96" alt="image-20260818203527-on6e4rk" src="https://github.com/user-attachments/assets/0636928d-4589-4621-b42a-977cbebdac1b" />

5. 除了以上，其他保持默认，然后保存，确保服务端已在运行  
   <img width="748" height="57" alt="image-20260818203628-0ai8wrb" src="https://github.com/user-attachments/assets/77a6a9d9-3fe6-4b91-945f-c807206ef495" />


‍

### ESPHome Frpc设置

1. 确保你的 esp32正常运行并已连接到wifi
2. 同一局域网的设备，浏览器打开 esp32的IP+frpc_web_port端口，比如`192.168.1.120:5004`

3. 使用你`substitutions`​内配置的`user`​和`password`​登录  
   <img width="515" height="461" alt="屏幕截图 2026-08-18 195110-20260818203958-mijr3ju" src="https://github.com/user-attachments/assets/c97da783-88de-40b1-a3ae-da593a37db5d" />


4. 进入主页，顶部是标题栏与状态栏，显示一些状态信息，右上角可以退出本次登录  
   <img width="894" height="128" alt="image-20260818204059-exw5pin" src="https://github.com/user-attachments/assets/48dcd1bd-dd28-4e41-a091-fe740cc785aa" />


5. 状态栏下方一栏目是基础链接设置

   - 勾选启用FRPC(装了不用，~~你是来拉屎的吧~~)
   - 服务器地址，可以填服务器公网ip，也可以填做了对应dns的域名（ip和域名在底层没有区别，域名只是多了一步dns解释到ip的步骤而已）
   - 服务器端口，对应lucky frps的监听端口
   - 用户名按你自己来，应与esphome节点位置、功能等相关，方便后面区分
   - Token，对应lucky frps的token
   - 勾选Token用于heartbeat和newworkconns
   - 各种秒数非特殊不需改（忽视我的那个3600）
   - 连接池数量建议设到1即可
   - 勾选TCP多路复用  
     <img width="969" height="608" alt="image-20260818204323-qlointq" src="https://github.com/user-attachments/assets/143b8b3c-1a5b-4668-a763-ec24db803d23" />

6. 再下来是TLS设置

   - <img width="944" height="313" alt="image-20260818210300-jqjziab" src="https://github.com/user-attachments/assets/db2476f6-273a-4b80-8d22-86c7c2af46fa" />


   - 勾选启用TLS和禁用TLS首字节
   - 跳过证书验证，可勾可不勾，这里建议不勾
   - TLS Server Name 留空不填
   - CA证书需要填写lucky frps的自签证书PEM，注意这个不是你自己的证书，这个证书是内置与lucky内的，程序运行时动态生产的证书，每个lucky实例都不一样，需要自行提取
   - 提取lucky frps证书:

     1. 下载github仓库内的python3脚本：fetch_frps_cert.py
     2. 在具有python3环境的设备上运行:`python fetch_frps_cert.py frps.xxxxxxx.cn 60530 frps_server_cert.pem`，（这里ip和域名都可以，对应到lucky frps设置的监听端口）
     3. 获取到CA会输出到文件frps_server_cert.pem，用文本编辑器打开它，将内容粘贴到CA证书框内，注意该证书存在有效期，大概会随着lucky版本更新续期，若新版本lucky与本组件不兼容，而本组件又不再维护，可直接勾选跳过证书验证即可

        ```yaml
        服务器    : frps.xxxxxxxxx.cn 60530
        主题      : <X509Name object '/O=lucky666CN/OU=lucky666CN/CN=Lucky'>
        签发者    : <X509Name object '/O=lucky666CN/OU=lucky666CN/CN=lucky666CN'>
        序列号    : 1eb69979fxxxxxxxxxxxxxxxxxxxxxxxxxxx
        有效期    : 20251105013125Z ~ 20280205013125Z
        SHA1 指纹 : CF:1F:13:F0:00:6E:DB:67:xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
        SHA256    : 3EF00A407612EAD0BEEED5BEEBxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
        已保存    : C:\Users\xxxx\Desktop\frpc_project\frps_server_cert.pem
        请把该文件内容粘贴到 frpc Web 页面“CA 证书（PEM，可选）”框。
        ```

7. 下一栏目是TCP代理设置

   - 当前一共可以设置4个TCP代理，满足大部分使用场景，再多内存遭不住
   - 以下是根据`substitutions`内配置设置的4个转发，其中api是必不可少的
   - 十分注意，你每个转发的远端端口，都会直接暴露到公网，因此，没有加密手段的服务不要代理
   - ota、api都已在固件配置内加密，esphome自带web也配置了 basic auth登录，frpc web也有登录验证，这些都是相对安全的
   - <img width="859" height="797" alt="image-20260818211041-k7sbn3u" src="https://github.com/user-attachments/assets/c6266673-d86c-4705-8537-bc7c643a5e3f" />

8. 最底部是配置应用按钮

   - 点击后会弹窗提示应用是否生效，如果新配置造成连接失败，会自动退回到上一版正确的连接（第一次就失败会被直接清空）  
     ​<img width="874" height="98" alt="image-20260818211640-mtcxd6r" src="https://github.com/user-attachments/assets/fa78606d-9607-4f13-add6-e83d8ac8b52c" />

9. 如果链接成功，观察lucky frps的状态窗口，就会出现刚才配置的代理端口  
   ​<img width="835" height="348" alt="image-20260818212015-m6rzwv7" src="https://github.com/user-attachments/assets/42238c7c-0fc3-4b52-83fc-cd4dab7fb60c" />


‍

### 四、ESPhome节点异地接入与访问

### 接入到HA

1. 进入HA的esphome集成，右上角添加设备，主机填写公网ip或域名都可以，端口填写TCP代理的API 远端端口，点击提交即可连接  
   ​<img width="563" height="380" alt="image-20260818212613-p6yzryx" src="https://github.com/user-attachments/assets/4f13f34f-8e67-442a-b857-456d99c30448" />

2. 如果你按照示例固件配置编写，会出现如下实体，注意关注Heap Min Free，如果项目还有其他传感器或者外设组件，这个值会更低，如果低到小于10KB，就会存在系统崩溃重启的风险，web服务占大头，尽量不要同时打开ephome官方we与frpc web  
   ​<img width="609" height="324" alt="image-20260818212757-iljxqdv" src="https://github.com/user-attachments/assets/f0e98535-e667-46c0-9e6b-664c979e3ec0" />
 
   <img width="505" height="168" alt="image-20260818212810-ur7oqsb" src="https://github.com/user-attachments/assets/ef0fc4ef-cabd-40fd-baae-3a4490676680" />
 
   <img width="510" height="231" alt="image-20260818212821-k9q7a2p" src="https://github.com/user-attachments/assets/3168b713-b39a-423a-911b-7e3fdd94865d" />


‍

### 远程OTA

- 远程OTA常用途径，web上传bin与esphome cli ota，web因为内存占用大，同时ota能不能成功，自行测试，这里主要说下esphome cli的ota方式
- 因为固件设置的ota端口与代理端口一致，因此，在cli编译并ota时，直接指定设备地址即可，域名和公网IP均可

  ```yaml
  esphome run xxxxxx.yaml --device frps.xxxxxxx.cn      
  ```

### 远程调试

- 远程调试主要是读日志，无线日志也是走的api端口，因为固件设置的api端口与代理端口一致，因此，在cli读log时，直接指定设备地址即可，域名和公网IP均可

  - 当然，`esphome run xxxxxx.yaml --device frps.xxxxxxx.cn`后也会自动进入log

  ```yaml
  esphome logs xxxxxx.yaml --device frps.xxxxxxx.cn      
  ```

‍

### 远程Web

- 远程打开esphome的web服务，可以直接使用公网ip+代理端口打开，如果你嫌ip不好记，可以用域名，但是域名访问分两种情况

  1. 如果是家里公网，域名http服务是没问题的
  2. 对于公有云服务器，你没有备案，厂商会拦截基于域名的http服务，因此必须使用https访问才行
- 正好lucky的反代服务就是干这个的，lucky怎么添加证书，怎么设置反代这路就不表了，教程足够多的了
- 把需要反代的后端地址设置为esphome的web tcp代理端口即可  
  ​<img width="373" height="257" alt="image-20260818215419-67pf12r" src="https://github.com/user-attachments/assets/fbf1a163-9015-4894-bd8c-1094743f827c" />
 
  <img width="765" height="318" alt="image-20260818215509-yw5es7e" src="https://github.com/user-attachments/assets/35fd93b5-2e01-4ca7-905c-1b0c30875803" />

