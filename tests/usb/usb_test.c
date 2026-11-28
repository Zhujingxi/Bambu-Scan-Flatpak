/*
 * usb_test.c - Verify Wine WinUSB / USB Hub / SetupAPI / CfgMgr32 stack
 *              for Bambu Scan (io.github.zhujingxi.BambuScan).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <initguid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

DEFINE_GUID(GUID_DEVINTERFACE_USB_HUB,
    0xf18a0e88, 0xc30c, 0x11d0, 0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8);
DEFINE_GUID(GUID_DEVINTERFACE_USB_DEVICE,
    0xa5dcbf10, 0x6530, 0x11d2, 0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed);
DEFINE_GUID(GUID_DEVINTERFACE_USB_HOST_CONTROLLER,
    0x3abf6f2d, 0x71c4, 0x462a, 0x8a, 0x92, 0x1e, 0x68, 0x61, 0xe6, 0xaf, 0x27);

#define FILE_DEVICE_USB FILE_DEVICE_UNKNOWN
#define USB_CTL_CODE(id) CTL_CODE(FILE_DEVICE_USB, (id), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_USB_GET_NODE_INFORMATION                USB_CTL_CODE(258)
#define IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION USB_CTL_CODE(260)
#define IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX  USB_CTL_CODE(274)
#define IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2 USB_CTL_CODE(279)

#pragma pack(push, 1)
typedef struct {
    UCHAR bLength;
    UCHAR bDescriptorType;
    USHORT bcdUSB;
    UCHAR bDeviceClass;
    UCHAR bDeviceSubClass;
    UCHAR bDeviceProtocol;
    UCHAR bMaxPacketSize0;
    USHORT idVendor;
    USHORT idProduct;
    USHORT bcdDevice;
    UCHAR iManufacturer;
    UCHAR iProduct;
    UCHAR iSerialNumber;
    UCHAR bNumConfigurations;
} USB_DEV_DESC;

typedef struct {
    UCHAR bDescriptorLength;
    UCHAR bDescriptorType;
    UCHAR bNumberOfPorts;
    USHORT wHubCharacteristics;
    UCHAR bPowerOnToPowerGood;
    UCHAR bHubControlCurrent;
    UCHAR bRemoveAndPowerMask[64];
} USB_HUB_DESC;

typedef struct {
    ULONG NodeType;
    USB_HUB_DESC HubDescriptor;
    BOOLEAN HubIsBusPowered;
} USB_NODE_INFO;

typedef struct {
    ULONG ConnectionIndex;
    USB_DEV_DESC DeviceDescriptor;
    UCHAR CurrentConfigurationValue;
    UCHAR Speed;
    BOOLEAN DeviceIsHub;
    USHORT DeviceAddress;
    ULONG NumberOfOpenPipes;
    ULONG ConnectionStatus;
} USB_NODE_CONN_EX;

typedef struct {
    ULONG ConnectionIndex;
    ULONG Length;
    ULONG SupportedUsbProtocols;
    ULONG Flags;
} USB_NODE_CONN_EX_V2;

typedef struct {
    UCHAR RequestType;
    UCHAR Request;
    USHORT Value;
    USHORT Index;
    USHORT Length;
} TEST_WINUSB_SETUP_PACKET;
#pragma pack(pop)

typedef PVOID WINUSB_IFACE_HANDLE;
typedef BOOL (WINAPI *PFN_WinUsb_Initialize)(HANDLE, WINUSB_IFACE_HANDLE *);
typedef BOOL (WINAPI *PFN_WinUsb_Free)(WINUSB_IFACE_HANDLE);
typedef BOOL (WINAPI *PFN_WinUsb_GetAssociatedInterface)(WINUSB_IFACE_HANDLE, UCHAR, WINUSB_IFACE_HANDLE *);
typedef BOOL (WINAPI *PFN_WinUsb_ControlTransfer)(WINUSB_IFACE_HANDLE, TEST_WINUSB_SETUP_PACKET, PUCHAR, ULONG, PULONG, LPOVERLAPPED);
typedef BOOL (WINAPI *PFN_WinUsb_ReadPipe)(WINUSB_IFACE_HANDLE, UCHAR, PUCHAR, ULONG, PULONG, LPOVERLAPPED);
typedef BOOL (WINAPI *PFN_WinUsb_WritePipe)(WINUSB_IFACE_HANDLE, UCHAR, PUCHAR, ULONG, PULONG, LPOVERLAPPED);
typedef BOOL (WINAPI *PFN_WinUsb_SetPipePolicy)(WINUSB_IFACE_HANDLE, UCHAR, ULONG, ULONG, PVOID);
typedef BOOL (WINAPI *PFN_WinUsb_GetPipePolicy)(WINUSB_IFACE_HANDLE, UCHAR, ULONG, PULONG, PVOID);

static int g_failures = 0;

static void check(int cond, const char *msg)
{
    if (cond) {
        printf("[PASS] %s\n", msg);
    } else {
        printf("[FAIL] %s (gle=%lu)\n", msg, GetLastError());
        g_failures++;
    }
}

static BOOL get_first_iface_path(const GUID *guid, char *out_path, DWORD out_size,
        SP_DEVINFO_DATA *out_devinfo, HDEVINFO *out_set)
{
    HDEVINFO set = SetupDiGetClassDevsA(guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA ifdata;
    SP_DEVINFO_DATA dinfo;
    BYTE buf[1024];
    SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_A *)buf;

    if (set == INVALID_HANDLE_VALUE)
        return FALSE;

    memset(&ifdata, 0, sizeof(ifdata));
    ifdata.cbSize = sizeof(ifdata);
    if (!SetupDiEnumDeviceInterfaces(set, NULL, guid, 0, &ifdata)) {
        SetupDiDestroyDeviceInfoList(set);
        return FALSE;
    }

    memset(&dinfo, 0, sizeof(dinfo));
    dinfo.cbSize = sizeof(dinfo);
    memset(buf, 0, sizeof(buf));
    detail->cbSize = sizeof(*detail);
    if (!SetupDiGetDeviceInterfaceDetailA(set, &ifdata, detail, sizeof(buf), NULL, &dinfo)) {
        SetupDiDestroyDeviceInfoList(set);
        return FALSE;
    }

    snprintf(out_path, out_size, "%s", detail->DevicePath);
    if (out_devinfo) *out_devinfo = dinfo;
    if (out_set) *out_set = set;
    else SetupDiDestroyDeviceInfoList(set);
    return TRUE;
}

static void fetch_usb_string(PFN_WinUsb_ControlTransfer pCtrl, WINUSB_IFACE_HANDLE wh, UCHAR idx, char *out, size_t out_sz)
{
    UCHAR raw[256];
    ULONG xferred = 0;
    TEST_WINUSB_SETUP_PACKET sp;

    out[0] = '\0';
    if (!idx) return;
    memset(&sp, 0, sizeof(sp));
    sp.RequestType = 0x80;
    sp.Request = 0x06;
    sp.Value = (USHORT)((3 << 8) | idx);
    sp.Index = 0x0409;
    sp.Length = sizeof(raw);

    if (pCtrl(wh, sp, raw, sizeof(raw), &xferred, NULL) && xferred >= 2) {
        size_t pos = 0;
        for (ULONG i = 2; i + 1 < xferred && pos + 1 < out_sz; i += 2) {
            out[pos++] = (char)raw[i];
        }
        out[pos] = '\0';
    }
}

int main(void)
{
    HMODULE hWinUsb;
    PFN_WinUsb_Initialize pInit;
    PFN_WinUsb_Free pFree;
    PFN_WinUsb_GetAssociatedInterface pAssoc;
    PFN_WinUsb_ControlTransfer pCtrl;
    PFN_WinUsb_ReadPipe pRead;
    PFN_WinUsb_WritePipe pWrite;
    PFN_WinUsb_SetPipePolicy pSetPol;
    PFN_WinUsb_GetPipePolicy pGetPol;

    char hcd_path[512] = {0}, hub_path[512] = {0};
    SP_DEVINFO_DATA hcd_info, hub_info;
    HDEVINFO hcd_set = INVALID_HANDLE_VALUE, hub_set = INVALID_HANDLE_VALUE;
    DEVINST child_dev = 0, parent_dev = 0;
    char enumerator[64] = {0};

    printf("=== Bambu Scan WinUSB / WineUSB Verification ===\n");

    /* 1. Verify winusb.dll exports */
    hWinUsb = LoadLibraryA("winusb.dll");
    check(hWinUsb != NULL, "LoadLibraryA(winusb.dll)");
    pInit   = hWinUsb ? (PFN_WinUsb_Initialize)GetProcAddress(hWinUsb, "WinUsb_Initialize") : NULL;
    pFree   = hWinUsb ? (PFN_WinUsb_Free)GetProcAddress(hWinUsb, "WinUsb_Free") : NULL;
    pAssoc  = hWinUsb ? (PFN_WinUsb_GetAssociatedInterface)GetProcAddress(hWinUsb, "WinUsb_GetAssociatedInterface") : NULL;
    pCtrl   = hWinUsb ? (PFN_WinUsb_ControlTransfer)GetProcAddress(hWinUsb, "WinUsb_ControlTransfer") : NULL;
    pRead   = hWinUsb ? (PFN_WinUsb_ReadPipe)GetProcAddress(hWinUsb, "WinUsb_ReadPipe") : NULL;
    pWrite  = hWinUsb ? (PFN_WinUsb_WritePipe)GetProcAddress(hWinUsb, "WinUsb_WritePipe") : NULL;
    pSetPol = hWinUsb ? (PFN_WinUsb_SetPipePolicy)GetProcAddress(hWinUsb, "WinUsb_SetPipePolicy") : NULL;
    pGetPol = hWinUsb ? (PFN_WinUsb_GetPipePolicy)GetProcAddress(hWinUsb, "WinUsb_GetPipePolicy") : NULL;
    check(pInit && pFree && pAssoc && pCtrl && pRead && pWrite && pSetPol && pGetPol,
          "All required WinUsb_* exports resolved");

    /* 2. Verify virtual HCD & Root Hub topology */
    BOOL got_hcd = get_first_iface_path(&GUID_DEVINTERFACE_USB_HOST_CONTROLLER, hcd_path, sizeof(hcd_path), &hcd_info, &hcd_set);
    check(got_hcd, "GUID_DEVINTERFACE_USB_HOST_CONTROLLER present");
    if (got_hcd) {
        printf("  HCD path: %s\n", hcd_path);
        check(CM_Get_Child(&child_dev, hcd_info.DevInst, 0) == CR_SUCCESS, "CM_Get_Child(HCD) returns Root Hub");
    }

    BOOL got_hub = get_first_iface_path(&GUID_DEVINTERFACE_USB_HUB, hub_path, sizeof(hub_path), &hub_info, &hub_set);
    check(got_hub, "GUID_DEVINTERFACE_USB_HUB present");
    if (got_hub) {
        printf("  Root Hub path: %s\n", hub_path);
        check(SetupDiGetDeviceRegistryPropertyA(hub_set, &hub_info, SPDRP_ENUMERATOR_NAME,
                NULL, (PBYTE)enumerator, sizeof(enumerator), NULL) && strcmp(enumerator, "USB") == 0,
              "Root Hub SPDRP_ENUMERATOR_NAME == 'USB'");
        check(CM_Get_Parent(&parent_dev, hub_info.DevInst, 0) == CR_SUCCESS,
              "CM_Get_Parent(Root Hub) returns HCD");
        if (got_hcd)
            check(child_dev == hub_info.DevInst && parent_dev == hcd_info.DevInst,
                  "HCD <-> Root Hub parent/child devinst match");

        HANDLE hHub = CreateFileA(hub_path, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        check(hHub != INVALID_HANDLE_VALUE, "CreateFileA(Root Hub) succeeds");
        if (hHub != INVALID_HANDLE_VALUE) {
            USB_NODE_INFO ninfo;
            DWORD bytes = 0;
            memset(&ninfo, 0, sizeof(ninfo));
            BOOL ok_info = DeviceIoControl(hHub, IOCTL_USB_GET_NODE_INFORMATION,
                    NULL, 0, &ninfo, sizeof(ninfo), &bytes, NULL);
            check(ok_info && ninfo.HubDescriptor.bNumberOfPorts >= 1,
                  "IOCTL_USB_GET_NODE_INFORMATION succeeds");
            printf("  Root Hub ports: %u\n", ninfo.HubDescriptor.bNumberOfPorts);

            USB_NODE_CONN_EX_V2 v2;
            memset(&v2, 0, sizeof(v2));
            v2.ConnectionIndex = 1;
            v2.Length = sizeof(v2);
            v2.SupportedUsbProtocols = 4; /* Usb300 */
            BOOL ok_v2 = DeviceIoControl(hHub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2,
                    &v2, sizeof(v2), &v2, sizeof(v2), &bytes, NULL);
            check(ok_v2 && (v2.SupportedUsbProtocols & 4) != 0,
                  "IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2 reports USB 3.0");

            /* Scan all ports for connected USB devices */
            for (ULONG p = 1; p <= ninfo.HubDescriptor.bNumberOfPorts; ++p) {
                USB_NODE_CONN_EX conn;
                memset(&conn, 0, sizeof(conn));
                conn.ConnectionIndex = p;
                if (DeviceIoControl(hHub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
                        &conn, sizeof(conn), &conn, sizeof(conn), &bytes, NULL) &&
                    conn.ConnectionStatus == 1) {
                    printf("  Port %lu: VID=%04X PID=%04X bcdUSB=%04X speed=%u cfg=%u\n",
                            p, conn.DeviceDescriptor.idVendor, conn.DeviceDescriptor.idProduct,
                            conn.DeviceDescriptor.bcdUSB, conn.Speed, conn.CurrentConfigurationValue);
                }
            }
            CloseHandle(hHub);
        }
    }

    if (hcd_set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(hcd_set);
    if (hub_set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(hub_set);

    /* 3. Enumerate GUID_DEVINTERFACE_USB_DEVICE and probe Bambu Lab S1 (39ed:0004) if attached */
    HDEVINFO dev_set = SetupDiGetClassDevsA(&GUID_DEVINTERFACE_USB_DEVICE, NULL, NULL,
            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (dev_set != INVALID_HANDLE_VALUE) {
        for (DWORD i = 0; ; ++i) {
            SP_DEVICE_INTERFACE_DATA ifdata;
            SP_DEVINFO_DATA dinfo;
            BYTE buf[1024];
            SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_A *)buf;
            char inst_id[256] = {0}, service[64] = {0};
            DWORD port = 0;

            memset(&ifdata, 0, sizeof(ifdata));
            ifdata.cbSize = sizeof(ifdata);
            if (!SetupDiEnumDeviceInterfaces(dev_set, NULL, &GUID_DEVINTERFACE_USB_DEVICE, i, &ifdata))
                break;

            memset(&dinfo, 0, sizeof(dinfo));
            dinfo.cbSize = sizeof(dinfo);
            memset(buf, 0, sizeof(buf));
            detail->cbSize = sizeof(*detail);
            if (!SetupDiGetDeviceInterfaceDetailA(dev_set, &ifdata, detail, sizeof(buf), NULL, &dinfo))
                continue;

            SetupDiGetDeviceInstanceIdA(dev_set, &dinfo, inst_id, sizeof(inst_id), NULL);
            SetupDiGetDeviceRegistryPropertyA(dev_set, &dinfo, SPDRP_SERVICE, NULL, (PBYTE)service, sizeof(service), NULL);
            SetupDiGetDeviceRegistryPropertyA(dev_set, &dinfo, SPDRP_ADDRESS, NULL, (PBYTE)&port, sizeof(port), NULL);
            printf("  USB device[%lu]: %s (service=%s, port=%lu, path=%s)\n",
                    i, inst_id, service, port, detail->DevicePath);

            if (strstr(inst_id, "VID_39ED&PID_0004") || strstr(inst_id, "vid_39ed&pid_0004")) {
                HANDLE hDev = CreateFileA(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
                check(hDev != INVALID_HANDLE_VALUE, "Bambu S1 CreateFileA succeeds");
                if (hDev != INVALID_HANDLE_VALUE) {
                    WINUSB_IFACE_HANDLE h0 = NULL, h1 = NULL, h2 = NULL;
                    check(pInit(hDev, &h0), "Bambu S1 WinUsb_Initialize (iface 0)");
                    if (h0) {
                        char mfr[128], prod[128], sn[128];
                        fetch_usb_string(pCtrl, h0, 1, mfr, sizeof(mfr));
                        fetch_usb_string(pCtrl, h0, 2, prod, sizeof(prod));
                        fetch_usb_string(pCtrl, h0, 3, sn, sizeof(sn));
                        printf("  Bambu S1 strings: mfr='%s' prod='%s' sn='%s'\n", mfr, prod, sn);
                        check(strcmp(mfr, "BambuLab") == 0, "Bambu S1 iManufacturer == 'BambuLab'");
                        check(pAssoc(h0, 0, &h1), "Bambu S1 WinUsb_GetAssociatedInterface(0 -> iface 1)");
                        check(pAssoc(h0, 1, &h2), "Bambu S1 WinUsb_GetAssociatedInterface(1 -> iface 2)");
                        if (h2) pFree(h2);
                        if (h1) pFree(h1);
                        pFree(h0);
                    }
                    CloseHandle(hDev);
                }
            }
        }
        SetupDiDestroyDeviceInfoList(dev_set);
    }

    printf("usb_test finished: failures=%d\n", g_failures);
    return g_failures ? 1 : 0;
}
