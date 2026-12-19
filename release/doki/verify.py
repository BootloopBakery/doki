#!/usr/bin/env python3
"""Check every key pair without publishing private material."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding
from vault import ROOT, ROLES, RUNTIME, keys


def verify(private, output):
    seen = set()
    fingerprints = []
    message = os.urandom(64)
    def check(key, bits):
        pub = key.public_key()
        n = pub.public_numbers()
        if n.n in seen or n.e != 65537 or pub.key_size != bits:
            raise ValueError("Duplicate or unexpected RSA key")
        seen.add(n.n)
        signature = key.sign(message, padding.PKCS1v15(), hashes.SHA256())
        pub.verify(signature, message, padding.PKCS1v15(), hashes.SHA256())
    def publish(name, fingerprint):
        file = output / name
        file.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(private / name, file)
        fingerprints.append(f"{fingerprint}  {name}\n")
    certs = ROLES['base'] + list(ROLES['apks'].values()) + ['apex/'+n for n in ROLES['apex']]
    for name in certs:
        key = serialization.load_der_private_key((private/(name+'.pk8')).read_bytes(),None)
        check(key,2048)
        fn = name+'.x509.pem'
        cert = x509.load_pem_x509_certificate((private/fn).read_bytes())
        cert.verify_directly_issued_by(cert)
        if cert.subject.rfc4514_string() != 'CN=reocat' or cert.public_key().public_numbers() != key.public_key().public_numbers():
            raise ValueError('Certificate mismatch for '+name)
        publish(fn,cert.fingerprint(hashes.SHA256()).hex())
    print(len(certs),'APK and APEX container certificates verified')
    avb = [('avb/'+p,2048) for p in ROLES['avb']] + [('apex/'+p,4096) for p in ROLES['apex']]
    with tempfile.TemporaryDirectory(dir=RUNTIME) as d:
        for name,bits in avb:
            pem = private/(name+'.pem')
            key = serialization.load_pem_private_key(pem.read_bytes(),None)
            check(key,bits)
            fn=name+'.avbpubkey'
            vbm=Path(d)/'vbmeta.img'
            pub=Path(d)/'pub'
            def avbtool(*args):
                subprocess.run(['avbtool',*args],check=True,stdout=subprocess.DEVNULL)
            avbtool('make_vbmeta_image','--key',pem,'--algorithm','SHA256_RSA'+str(bits),'--output',vbm)
            avbtool('verify_image','--image',vbm,'--key',pem)
            avbtool('info_image','--image',vbm,'--output_pubkey',pub)
            if pub.read_bytes() != (private/fn).read_bytes():
                raise ValueError('AVB public key mismatch for '+name)
            publish(fn,hashlib.sha256(pub.read_bytes()).hexdigest())
    print(len(avb),'AVB and APEX payload keys verified')
    (output/'fingerprints.txt').write_text(''.join(sorted(fingerprints)))
    print(len(seen),'distinct RSA key pairs verified')


if __name__ == '__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--offline', type=Path, help='verify an independent backup without the login keyring')
    parser.add_argument('--export-public',action='store_true',help='create a new public reference directory')
    args=parser.parse_args()
    with keys(args.offline) as material, tempfile.TemporaryDirectory(dir=RUNTIME) as d:
        output = Path(d)
        verify(material,output)
        if args.export_public:
            shutil.copytree(output, ROOT/'public')
        else:
            for file in output.rglob('*'):
                if file.is_file() and (ROOT/'public'/file.relative_to(output)).read_bytes()!=file.read_bytes():
                    raise ValueError("Public reference does not match "+file.name)
            print("Public references match")
