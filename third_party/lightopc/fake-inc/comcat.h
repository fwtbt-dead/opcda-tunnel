#ifndef __IOPCServerList_FWD_DEFINED__
#define __IOPCServerList_FWD_DEFINED__
#endif
#ifndef __IOPCServerList_INTERFACE_DEFINED__
#define __IOPCServerList_INTERFACE_DEFINED__
#endif
#ifndef __OPCCOMN_LIBRARY_DEFINED__
#define __OPCCOMN_LIBRARY_DEFINED__
#endif
/* typdefs for category id, same as in Windows SDK comcat.h */
#ifndef __CATID_DEFINED__
#define __CATID_DEFINED__
typedef GUID CATID;
typedef CATID *LPCATID;
typedef const CATID *LPCCATID;
#ifdef __cplusplus
typedef const CATID& REFCATID;
#endif
#endif

#define LO_FAKE_COMCAT
