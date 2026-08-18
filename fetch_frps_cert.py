#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""抓取 frps TLS 证书并保存为 PEM，用于 ESPHome frpc 的证书固定（pinning）。

用法:
  python fetch_frps_cert.py [服务器地址] [端口] [输出文件]
示例:
  python fetch_frps_cert.py frps.xxxxx.com 1234 frps_server_cert.pem

抓取后把输出文件的内容粘贴到 frpc Web 页面的“CA 证书（PEM，可选）”框，
并取消勾选“跳过证书验证”。证书更新/到期后重新运行本脚本并更新配置。
"""

import hashlib
import os
import socket
import ssl
import sys
import warnings

from OpenSSL import crypto

warnings.filterwarnings("ignore", category=DeprecationWarning)


def main():
    host = sys.argv[1]
    port = int(sys.argv[2])
    out = sys.argv[3] if len(sys.argv) > 3 else "frps_server_cert.pem"

    # 与 frpc 一致：先发 0x17 首字节，再走 TLS（无 SNI）
    s = socket.create_connection((host, port), timeout=10)
    s.send(b"\x17")
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    t = ctx.wrap_socket(s, server_hostname=None)
    der = t.getpeercert(binary_form=True)
    t.close()

    cert = crypto.load_certificate(crypto.FILETYPE_ASN1, der)
    serial = format(cert.get_serial_number(), "x")
    print("服务器    :", host, port)
    print("主题      :", cert.get_subject())
    print("签发者    :", cert.get_issuer())
    print("序列号    :", serial)
    print("有效期    :", cert.get_notBefore().decode(), "~", cert.get_notAfter().decode())
    print("SHA1 指纹 :", cert.digest("sha1").decode())
    print("SHA256    :", hashlib.sha256(der).hexdigest().upper())

    pem = ssl.DER_cert_to_PEM_cert(der)
    if os.path.exists(out):
        old = open(out, "rb").read()
        print("与已保存文件一致:", old == pem.encode("utf-8"))
    with open(out, "w", encoding="utf-8") as f:
        f.write(pem)
    print("已保存    :", os.path.abspath(out))
    print("请把该文件内容粘贴到 frpc Web 页面“CA 证书（PEM，可选）”框。")


if __name__ == "__main__":
    main()
