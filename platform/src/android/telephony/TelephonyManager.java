package android.telephony;

/** Offline telephony surface: one GSM phone with a ready SIM and no modem. */
public class TelephonyManager {
    private static final String DEVICE_ID = "000000000000000";
    private static final String OPERATOR = "00101";
    private static final String SUBSCRIBER_ID = "001010000000000";
    private static final String SIM_SERIAL = "89000000000000000000";

    public static final String ACTION_CARRIER_MESSAGING_CLIENT_SERVICE = "android.telephony.action.CARRIER_MESSAGING_CLIENT_SERVICE";
    public static final String ACTION_CARRIER_SIGNAL_DEFAULT_NETWORK_AVAILABLE = "android.telephony.action.CARRIER_SIGNAL_DEFAULT_NETWORK_AVAILABLE";
    public static final String ACTION_CARRIER_SIGNAL_PCO_VALUE = "android.telephony.action.CARRIER_SIGNAL_PCO_VALUE";
    public static final String ACTION_CARRIER_SIGNAL_REDIRECTED = "android.telephony.action.CARRIER_SIGNAL_REDIRECTED";
    public static final String ACTION_CARRIER_SIGNAL_REQUEST_NETWORK_FAILED = "android.telephony.action.CARRIER_SIGNAL_REQUEST_NETWORK_FAILED";
    public static final String ACTION_CARRIER_SIGNAL_RESET = "android.telephony.action.CARRIER_SIGNAL_RESET";
    public static final String ACTION_CONFIGURE_VOICEMAIL = "android.telephony.action.CONFIGURE_VOICEMAIL";
    public static final String ACTION_MULTI_SIM_CONFIG_CHANGED = "android.telephony.action.MULTI_SIM_CONFIG_CHANGED";
    public static final String ACTION_NETWORK_COUNTRY_CHANGED = "android.telephony.action.NETWORK_COUNTRY_CHANGED";
    public static final String ACTION_PHONE_STATE_CHANGED = "android.intent.action.PHONE_STATE";
    public static final String ACTION_RESET_MOBILE_NETWORK_SETTINGS = "android.telephony.action.RESET_MOBILE_NETWORK_SETTINGS";
    public static final String ACTION_RESPOND_VIA_MESSAGE = "android.intent.action.RESPOND_VIA_MESSAGE";
    public static final String ACTION_SECRET_CODE = "android.telephony.action.SECRET_CODE";
    public static final String ACTION_SHOW_VOICEMAIL_NOTIFICATION = "android.telephony.action.SHOW_VOICEMAIL_NOTIFICATION";
    public static final String ACTION_SUBSCRIPTION_CARRIER_IDENTITY_CHANGED = "android.telephony.action.SUBSCRIPTION_CARRIER_IDENTITY_CHANGED";
    public static final String ACTION_SUBSCRIPTION_SPECIFIC_CARRIER_IDENTITY_CHANGED = "android.telephony.action.SUBSCRIPTION_SPECIFIC_CARRIER_IDENTITY_CHANGED";
    public static final int ALLOWED_NETWORK_TYPES_REASON_CARRIER = 2;
    public static final int ALLOWED_NETWORK_TYPES_REASON_USER = 0;
    public static final int APPTYPE_CSIM = 4;
    public static final int APPTYPE_ISIM = 5;
    public static final int APPTYPE_RUIM = 3;
    public static final int APPTYPE_SIM = 1;
    public static final int APPTYPE_UNKNOWN = 0;
    public static final int APPTYPE_USIM = 2;
    public static final int AUTHTYPE_EAP_AKA = 129;
    public static final int AUTHTYPE_EAP_SIM = 128;
    public static final int AUTHTYPE_GBA_BOOTSTRAP = 132;
    public static final int AUTHTYPE_GBA_NAF_KEY_EXTERNAL = 133;
    public static final int CALL_COMPOSER_STATUS_BUSINESS_ONLY = 2;
    public static final int CALL_COMPOSER_STATUS_OFF = 0;
    public static final int CALL_COMPOSER_STATUS_ON = 1;
    public static final int CALL_STATE_IDLE = 0;
    public static final int CALL_STATE_OFFHOOK = 2;
    public static final int CALL_STATE_RINGING = 1;
    public static final String CAPABILITY_SLICING_CONFIG_SUPPORTED = "CAPABILITY_SLICING_CONFIG_SUPPORTED";
    public static final int CARRIER_RESTRICTION_STATUS_NOT_RESTRICTED = 1;
    public static final int CARRIER_RESTRICTION_STATUS_RESTRICTED = 2;
    public static final int CARRIER_RESTRICTION_STATUS_RESTRICTED_TO_CALLER = 3;
    public static final int CARRIER_RESTRICTION_STATUS_UNKNOWN = 0;
    public static final int CDMA_ROAMING_MODE_AFFILIATED = 1;
    public static final int CDMA_ROAMING_MODE_ANY = 2;
    public static final int CDMA_ROAMING_MODE_HOME = 0;
    public static final int CDMA_ROAMING_MODE_RADIO_DEFAULT = -1;
    public static final int DATA_ACTIVITY_DORMANT = 4;
    public static final int DATA_ACTIVITY_IN = 1;
    public static final int DATA_ACTIVITY_INOUT = 3;
    public static final int DATA_ACTIVITY_NONE = 0;
    public static final int DATA_ACTIVITY_OUT = 2;
    public static final int DATA_CONNECTED = 2;
    public static final int DATA_CONNECTING = 1;
    public static final int DATA_DISCONNECTED = 0;
    public static final int DATA_DISCONNECTING = 4;
    public static final int DATA_ENABLED_REASON_CARRIER = 2;
    public static final int DATA_ENABLED_REASON_OVERRIDE = 4;
    public static final int DATA_ENABLED_REASON_POLICY = 1;
    public static final int DATA_ENABLED_REASON_THERMAL = 3;
    public static final int DATA_ENABLED_REASON_UNKNOWN = -1;
    public static final int DATA_ENABLED_REASON_USER = 0;
    public static final int DATA_HANDOVER_IN_PROGRESS = 5;
    public static final int DATA_SUSPENDED = 3;
    public static final int DATA_UNKNOWN = -1;
    public static final int DEFAULT_PORT_INDEX = 0;
    public static final int ERI_FLASH = 2;
    public static final int ERI_OFF = 1;
    public static final int ERI_ON = 0;
    public static final String EVENT_DISPLAY_EMERGENCY_MESSAGE = "android.telephony.event.DISPLAY_EMERGENCY_MESSAGE";
    public static final String EXTRA_ACTIVE_SIM_SUPPORTED_COUNT = "android.telephony.extra.ACTIVE_SIM_SUPPORTED_COUNT";
    public static final String EXTRA_APN_PROTOCOL = "android.telephony.extra.APN_PROTOCOL";
    public static final String EXTRA_APN_TYPE = "android.telephony.extra.APN_TYPE";
    public static final String EXTRA_CALL_VOICEMAIL_INTENT = "android.telephony.extra.CALL_VOICEMAIL_INTENT";
    public static final String EXTRA_CARRIER_ID = "android.telephony.extra.CARRIER_ID";
    public static final String EXTRA_CARRIER_NAME = "android.telephony.extra.CARRIER_NAME";
    public static final String EXTRA_DATA_FAIL_CAUSE = "android.telephony.extra.DATA_FAIL_CAUSE";
    public static final String EXTRA_DEFAULT_NETWORK_AVAILABLE = "android.telephony.extra.DEFAULT_NETWORK_AVAILABLE";
    public static final String EXTRA_EMERGENCY_CALL_TO_SATELLITE_HANDOVER_TYPE = "android.telephony.extra.EMERGENCY_CALL_TO_SATELLITE_HANDOVER_TYPE";
    public static final String EXTRA_EMERGENCY_CALL_TO_SATELLITE_LAUNCH_INTENT = "android.telephony.extra.EMERGENCY_CALL_TO_SATELLITE_LAUNCH_INTENT";
    public static final String EXTRA_HIDE_PUBLIC_SETTINGS = "android.telephony.extra.HIDE_PUBLIC_SETTINGS";
    public static final String EXTRA_INCOMING_NUMBER = "incoming_number";
    public static final String EXTRA_IS_REFRESH = "android.telephony.extra.IS_REFRESH";
    public static final String EXTRA_LAST_KNOWN_NETWORK_COUNTRY = "android.telephony.extra.LAST_KNOWN_NETWORK_COUNTRY";
    public static final String EXTRA_LAUNCH_VOICEMAIL_SETTINGS_INTENT = "android.telephony.extra.LAUNCH_VOICEMAIL_SETTINGS_INTENT";
    public static final String EXTRA_NETWORK_COUNTRY = "android.telephony.extra.NETWORK_COUNTRY";
    public static final String EXTRA_NOTIFICATION_COUNT = "android.telephony.extra.NOTIFICATION_COUNT";
    public static final String EXTRA_PCO_ID = "android.telephony.extra.PCO_ID";
    public static final String EXTRA_PCO_VALUE = "android.telephony.extra.PCO_VALUE";
    public static final String EXTRA_PHONE_ACCOUNT_HANDLE = "android.telephony.extra.PHONE_ACCOUNT_HANDLE";
    public static final String EXTRA_REDIRECTION_URL = "android.telephony.extra.REDIRECTION_URL";
    public static final String EXTRA_SPECIFIC_CARRIER_ID = "android.telephony.extra.SPECIFIC_CARRIER_ID";
    public static final String EXTRA_SPECIFIC_CARRIER_NAME = "android.telephony.extra.SPECIFIC_CARRIER_NAME";
    public static final String EXTRA_STATE = "state";
    public static final String EXTRA_STATE_IDLE = "IDLE";
    public static final String EXTRA_STATE_OFFHOOK = "OFFHOOK";
    public static final String EXTRA_STATE_RINGING = "RINGING";
    public static final String EXTRA_SUBSCRIPTION_ID = "android.telephony.extra.SUBSCRIPTION_ID";
    public static final String EXTRA_VOICEMAIL_NUMBER = "android.telephony.extra.VOICEMAIL_NUMBER";
    public static final int INCLUDE_LOCATION_DATA_COARSE = 1;
    public static final int INCLUDE_LOCATION_DATA_FINE = 2;
    public static final int INCLUDE_LOCATION_DATA_NONE = 0;
    public static final String METADATA_HIDE_VOICEMAIL_SETTINGS_MENU = "android.telephony.HIDE_VOICEMAIL_SETTINGS_MENU";
    public static final int MULTISIM_ALLOWED = 0;
    public static final int MULTISIM_NOT_SUPPORTED_BY_CARRIER = 2;
    public static final int MULTISIM_NOT_SUPPORTED_BY_HARDWARE = 1;
    public static final int NETWORK_SELECTION_MODE_AUTO = 1;
    public static final int NETWORK_SELECTION_MODE_MANUAL = 2;
    public static final int NETWORK_SELECTION_MODE_UNKNOWN = 0;
    public static final int NETWORK_TYPE_1xRTT = 7;
    public static final long NETWORK_TYPE_BITMASK_1xRTT = 64L;
    public static final long NETWORK_TYPE_BITMASK_CDMA = 8L;
    public static final long NETWORK_TYPE_BITMASK_EDGE = 2L;
    public static final long NETWORK_TYPE_BITMASK_EHRPD = 8192L;
    public static final long NETWORK_TYPE_BITMASK_EVDO_0 = 16L;
    public static final long NETWORK_TYPE_BITMASK_EVDO_A = 32L;
    public static final long NETWORK_TYPE_BITMASK_EVDO_B = 2048L;
    public static final long NETWORK_TYPE_BITMASK_GPRS = 1L;
    public static final long NETWORK_TYPE_BITMASK_GSM = 32768L;
    public static final long NETWORK_TYPE_BITMASK_HSDPA = 128L;
    public static final long NETWORK_TYPE_BITMASK_HSPA = 512L;
    public static final long NETWORK_TYPE_BITMASK_HSPAP = 16384L;
    public static final long NETWORK_TYPE_BITMASK_HSUPA = 256L;
    public static final long NETWORK_TYPE_BITMASK_IWLAN = 131072L;
    public static final long NETWORK_TYPE_BITMASK_LTE = 4096L;
    public static final long NETWORK_TYPE_BITMASK_LTE_CA = 262144L;
    public static final long NETWORK_TYPE_BITMASK_NR = 524288L;
    public static final long NETWORK_TYPE_BITMASK_TD_SCDMA = 65536L;
    public static final long NETWORK_TYPE_BITMASK_UMTS = 4L;
    public static final long NETWORK_TYPE_BITMASK_UNKNOWN = 0L;
    public static final int NETWORK_TYPE_CDMA = 4;
    public static final int NETWORK_TYPE_EDGE = 2;
    public static final int NETWORK_TYPE_EHRPD = 14;
    public static final int NETWORK_TYPE_EVDO_0 = 5;
    public static final int NETWORK_TYPE_EVDO_A = 6;
    public static final int NETWORK_TYPE_EVDO_B = 12;
    public static final int NETWORK_TYPE_GPRS = 1;
    public static final int NETWORK_TYPE_GSM = 16;
    public static final int NETWORK_TYPE_HSDPA = 8;
    public static final int NETWORK_TYPE_HSPA = 10;
    public static final int NETWORK_TYPE_HSPAP = 15;
    public static final int NETWORK_TYPE_HSUPA = 9;
    public static final int NETWORK_TYPE_IDEN = 11;
    public static final int NETWORK_TYPE_IWLAN = 18;
    public static final int NETWORK_TYPE_LTE = 13;
    public static final int NETWORK_TYPE_NR = 20;
    public static final int NETWORK_TYPE_TD_SCDMA = 17;
    public static final int NETWORK_TYPE_UMTS = 3;
    public static final int NETWORK_TYPE_UNKNOWN = 0;
    public static final int PHONE_TYPE_CDMA = 2;
    public static final int PHONE_TYPE_GSM = 1;
    public static final int PHONE_TYPE_NONE = 0;
    public static final int PHONE_TYPE_SIP = 3;
    public static final int PREMIUM_CAPABILITY_PRIORITIZE_LATENCY = 34;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_ALREADY_IN_PROGRESS = 4;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_ALREADY_PURCHASED = 3;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_CARRIER_DISABLED = 7;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_CARRIER_ERROR = 8;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_ENTITLEMENT_CHECK_FAILED = 13;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_FEATURE_NOT_SUPPORTED = 10;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_NETWORK_NOT_AVAILABLE = 12;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_NOT_DEFAULT_DATA_SUBSCRIPTION = 14;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_NOT_FOREGROUND = 5;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_PENDING_NETWORK_SETUP = 15;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_REQUEST_FAILED = 11;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_SUCCESS = 1;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_THROTTLED = 2;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_TIMEOUT = 9;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_USER_CANCELED = 6;
    public static final int PURCHASE_PREMIUM_CAPABILITY_RESULT_USER_DISABLED = 16;
    public static final int SET_OPPORTUNISTIC_SUB_INACTIVE_SUBSCRIPTION = 2;
    public static final int SET_OPPORTUNISTIC_SUB_NO_OPPORTUNISTIC_SUB_AVAILABLE = 3;
    public static final int SET_OPPORTUNISTIC_SUB_REMOTE_SERVICE_EXCEPTION = 4;
    public static final int SET_OPPORTUNISTIC_SUB_SUCCESS = 0;
    public static final int SET_OPPORTUNISTIC_SUB_VALIDATION_FAILED = 1;
    public static final int SIM_STATE_ABSENT = 1;
    public static final int SIM_STATE_CARD_IO_ERROR = 8;
    public static final int SIM_STATE_CARD_RESTRICTED = 9;
    public static final int SIM_STATE_NETWORK_LOCKED = 4;
    public static final int SIM_STATE_NOT_READY = 6;
    public static final int SIM_STATE_PERM_DISABLED = 7;
    public static final int SIM_STATE_PIN_REQUIRED = 2;
    public static final int SIM_STATE_PUK_REQUIRED = 3;
    public static final int SIM_STATE_READY = 5;
    public static final int SIM_STATE_UNKNOWN = 0;
    public static final int TTY_MODE_FULL = 1;
    public static final int TTY_MODE_HCO = 2;
    public static final int TTY_MODE_OFF = 0;
    public static final int TTY_MODE_VCO = 3;
    public static final int UNINITIALIZED_CARD_ID = -2;
    public static final int UNKNOWN_CARRIER_ID = -1;
    public static final int UNSUPPORTED_CARD_ID = -1;
    public static final int UPDATE_AVAILABLE_NETWORKS_ABORTED = 2;
    public static final int UPDATE_AVAILABLE_NETWORKS_DISABLE_MODEM_FAIL = 5;
    public static final int UPDATE_AVAILABLE_NETWORKS_ENABLE_MODEM_FAIL = 6;
    public static final int UPDATE_AVAILABLE_NETWORKS_INVALID_ARGUMENTS = 3;
    public static final int UPDATE_AVAILABLE_NETWORKS_MULTIPLE_NETWORKS_NOT_SUPPORTED = 7;
    public static final int UPDATE_AVAILABLE_NETWORKS_NO_CARRIER_PRIVILEGE = 4;
    public static final int UPDATE_AVAILABLE_NETWORKS_NO_OPPORTUNISTIC_SUB_AVAILABLE = 8;
    public static final int UPDATE_AVAILABLE_NETWORKS_REMOTE_SERVICE_EXCEPTION = 9;
    public static final int UPDATE_AVAILABLE_NETWORKS_SERVICE_IS_DISABLED = 10;
    public static final int UPDATE_AVAILABLE_NETWORKS_SUCCESS = 0;
    public static final int UPDATE_AVAILABLE_NETWORKS_UNKNOWN_FAILURE = 1;
    public static final int USSD_ERROR_SERVICE_UNAVAIL = -2;
    public static final int USSD_RETURN_FAILURE = -1;
    public static final String VVM_TYPE_CVVM = "vvm_type_cvvm";
    public static final String VVM_TYPE_OMTP = "vvm_type_omtp";

    public TelephonyManager() {
    }

    public boolean canChangeDtmfToneLength() {
        return false;
    }

    public void clearSignalStrengthUpdateRequest(android.telephony.SignalStrengthUpdateRequest arg) {
    }

    public android.telephony.TelephonyManager createForPhoneAccountHandle(android.telecom.PhoneAccountHandle arg) {
        return this;
    }

    public android.telephony.TelephonyManager createForSubscriptionId(int arg) {
        return this;
    }

    public boolean doesSwitchMultiSimConfigTriggerReboot() {
        return false;
    }

    public int getActiveModemCount() {
        return 1;
    }

    public java.util.List<android.telephony.CellInfo> getAllCellInfo() {
        return java.util.Collections.emptyList();
    }

    public long getAllowedNetworkTypesForReason(int arg) {
        return 0L;
    }

    public int getCallComposerStatus() {
        return 0;
    }

    public int getCallState() {
        return CALL_STATE_IDLE;
    }

    public int getCallStateForSubscription() {
        return CALL_STATE_IDLE;
    }

    public int getCardIdForDefaultEuicc() {
        return UNSUPPORTED_CARD_ID;
    }

    public android.os.PersistableBundle getCarrierConfig() {
        return new android.os.PersistableBundle();
    }

    public int getCarrierIdFromSimMccMnc() {
        return -1;
    }

    public void getCarrierRestrictionStatus(java.util.concurrent.Executor executor, java.util.function.Consumer<Integer> consumer) {
        executor.execute(() -> consumer.accept(CARRIER_RESTRICTION_STATUS_NOT_RESTRICTED));
    }

    @SuppressWarnings("deprecation")
    public java.util.List<android.telephony.NeighboringCellInfo> getNeighboringCellInfo() {
        return java.util.Collections.emptyList();
    }

    public android.telephony.CellLocation getCellLocation() {
        return null;
    }

    public int getCurrentTtyMode() {
        return 0;
    }

    public int getDataActivity() {
        return DATA_ACTIVITY_NONE;
    }

    public int getDataNetworkType() {
        return NETWORK_TYPE_UNKNOWN;
    }

    public int getDataState() {
        return DATA_DISCONNECTED;
    }

    public String getDeviceId() {
        return DEVICE_ID;
    }

    public String getDeviceId(int arg) {
        return DEVICE_ID;
    }

    public String getDeviceSoftwareVersion() {
        return null;
    }

    public java.util.Map<Integer, java.util.List<android.telephony.emergency.EmergencyNumber>> getEmergencyNumberList() {
        return java.util.Collections.emptyMap();
    }

    public java.util.Map<Integer, java.util.List<android.telephony.emergency.EmergencyNumber>> getEmergencyNumberList(int arg) {
        return java.util.Collections.emptyMap();
    }

    public java.util.List<String> getEquivalentHomePlmns() {
        return java.util.Collections.emptyList();
    }

    public String[] getForbiddenPlmns() {
        return new String[0];
    }

    public String getGroupIdLevel1() {
        return null;
    }

    public String getIccAuthentication(int arg, int arg2, String arg3) {
        return null;
    }

    public String getImei() {
        return DEVICE_ID;
    }

    public String getImei(int arg) {
        return DEVICE_ID;
    }

    public String getLine1Number() {
        return null;
    }

    public String getManualNetworkSelectionPlmn() {
        return null;
    }

    public String getManufacturerCode() {
        return null;
    }

    public String getManufacturerCode(int arg) {
        return null;
    }

    public static long getMaximumCallComposerPictureSize() {
        return 0L;
    }

    public String getMeid() {
        return DEVICE_ID;
    }

    public String getMeid(int arg) {
        return DEVICE_ID;
    }

    public String getMmsUAProfUrl() {
        return "";
    }

    public String getMmsUserAgent() {
        return "";
    }

    public String getNai() {
        return null;
    }

    public String getNetworkCountryIso() {
        return "";
    }

    public String getNetworkCountryIso(int arg) {
        return "";
    }

    public String getNetworkOperator() {
        return "";
    }

    public String getNetworkOperatorName() {
        return "";
    }

    public int getNetworkSelectionMode() {
        return 0;
    }

    public void getNetworkSlicingConfiguration(java.util.concurrent.Executor executor, android.os.OutcomeReceiver<android.telephony.data.NetworkSlicingConfig, android.telephony.TelephonyManager.NetworkSlicingException> receiver) {
        executor.execute(() -> receiver.onError(new NetworkSlicingException()));
    }

    public String getNetworkSpecifier() {
        return null;
    }

    public int getNetworkType() {
        return NETWORK_TYPE_UNKNOWN;
    }

    public android.telecom.PhoneAccountHandle getPhoneAccountHandle() {
        return null;
    }

    public int getPhoneCount() {
        return 1;
    }

    public int getPhoneType() {
        return PHONE_TYPE_GSM;
    }

    public int getPreferredOpportunisticDataSubscription() {
        return -1;
    }

    public String getPrimaryImei() {
        return DEVICE_ID;
    }

    public android.telephony.ServiceState getServiceState() {
        return new android.telephony.ServiceState();
    }

    public android.telephony.ServiceState getServiceState(int arg) {
        return new android.telephony.ServiceState();
    }

    public android.telephony.ServiceState getServiceStateForSlot(int arg) {
        return new android.telephony.ServiceState();
    }

    public android.telephony.SignalStrength getSignalStrength() {
        return null;
    }

    public int getSimCarrierId() {
        return -1;
    }

    public CharSequence getSimCarrierIdName() {
        return null;
    }

    public String getSimCountryIso() {
        return "";
    }

    public String getSimOperator() {
        return OPERATOR;
    }

    public String getSimOperatorName() {
        return "";
    }

    public String getSimSerialNumber() {
        return SIM_SERIAL;
    }

    public int getSimSpecificCarrierId() {
        return -1;
    }

    public CharSequence getSimSpecificCarrierIdName() {
        return null;
    }

    public int getSimState() {
        return SIM_STATE_READY;
    }

    public int getSimState(int arg) {
        return SIM_STATE_READY;
    }

    public String getSubscriberId() {
        return SUBSCRIBER_ID;
    }

    public int getSubscriptionId() {
        return 1;
    }

    public int getSubscriptionId(android.telecom.PhoneAccountHandle arg) {
        return 1;
    }

    public int getSupportedModemCount() {
        return 1;
    }

    public long getSupportedRadioAccessFamily() {
        return 0L;
    }

    public String getTypeAllocationCode() {
        return null;
    }

    public String getTypeAllocationCode(int arg) {
        return null;
    }

    public java.util.List<android.telephony.UiccCardInfo> getUiccCardsInfo() {
        return java.util.Collections.emptyList();
    }

    public String getVisualVoicemailPackageName() {
        return null;
    }

    public String getVoiceMailAlphaTag() {
        return "";
    }

    public String getVoiceMailNumber() {
        return null;
    }

    public int getVoiceNetworkType() {
        return NETWORK_TYPE_UNKNOWN;
    }

    public android.net.Uri getVoicemailRingtoneUri(android.telecom.PhoneAccountHandle arg) {
        return null;
    }

    public boolean hasCarrierPrivileges() {
        return false;
    }

    public boolean hasIccCard() {
        return true;
    }

    public boolean iccCloseLogicalChannel(int arg) {
        return false;
    }

    public byte[] iccExchangeSimIO(int arg, int arg2, int arg3, int arg4, int arg5, String arg6) {
        return null;
    }

    public android.telephony.IccOpenLogicalChannelResponse iccOpenLogicalChannel(String arg) {
        return null;
    }

    public android.telephony.IccOpenLogicalChannelResponse iccOpenLogicalChannel(String arg, int arg2) {
        return null;
    }

    public String iccTransmitApduBasicChannel(int arg, int arg2, int arg3, int arg4, int arg5, String arg6) {
        return null;
    }

    public String iccTransmitApduLogicalChannel(int arg, int arg2, int arg3, int arg4, int arg5, int arg6, String arg7) {
        return null;
    }

    public boolean isConcurrentVoiceAndDataSupported() {
        return false;
    }

    public boolean isDataCapable() {
        return true;
    }

    public boolean isDataConnectionAllowed() {
        return true;
    }

    public boolean isDataEnabled() {
        return false;
    }

    public boolean isDataEnabledForReason(int arg) {
        return false;
    }

    public boolean isDataRoamingEnabled() {
        return false;
    }

    public boolean isDeviceSmsCapable() {
        return true;
    }

    public boolean isDeviceVoiceCapable() {
        return true;
    }

    public boolean isEmergencyNumber(String arg) {
        return false;
    }

    public boolean isHearingAidCompatibilitySupported() {
        return false;
    }

    public boolean isManualNetworkSelectionAllowed() {
        return false;
    }

    public boolean isModemEnabledForSlot(int arg) {
        return true;
    }

    public int isMultiSimSupported() {
        return MULTISIM_NOT_SUPPORTED_BY_HARDWARE;
    }

    public boolean isNetworkRoaming() {
        return false;
    }

    public boolean isPremiumCapabilityAvailableForPurchase(int arg) {
        return false;
    }

    public boolean isRadioInterfaceCapabilitySupported(String arg) {
        return false;
    }

    public boolean isRttSupported() {
        return false;
    }

    public boolean isSmsCapable() {
        return true;
    }

    public boolean isTtyModeSupported() {
        return false;
    }

    public boolean isVoiceCapable() {
        return true;
    }

    public boolean isVoicemailVibrationEnabled(android.telecom.PhoneAccountHandle arg) {
        return false;
    }

    public boolean isWorldPhone() {
        return false;
    }

    public void listen(android.telephony.PhoneStateListener arg, int arg2) {
    }

    public void purchasePremiumCapability(int arg, java.util.concurrent.Executor executor, java.util.function.Consumer<Integer> consumer) {
        executor.execute(() -> consumer.accept(PURCHASE_PREMIUM_CAPABILITY_RESULT_FEATURE_NOT_SUPPORTED));
    }

    public void rebootModem() {
    }

    public void registerTelephonyCallback(int arg, java.util.concurrent.Executor executor, android.telephony.TelephonyCallback callback) {
    }

    public void registerTelephonyCallback(java.util.concurrent.Executor executor, android.telephony.TelephonyCallback callback) {
    }

    public void requestCellInfoUpdate(java.util.concurrent.Executor executor, android.telephony.TelephonyManager.CellInfoCallback callback) {
        executor.execute(() -> callback.onCellInfo(java.util.Collections.emptyList()));
    }

    public android.telephony.NetworkScan requestNetworkScan(android.telephony.NetworkScanRequest arg, java.util.concurrent.Executor executor, android.telephony.TelephonyScanManager.NetworkScanCallback callback) {
        executor.execute(() -> { callback.onResults(java.util.Collections.emptyList()); callback.onComplete(); });
        return null;
    }

    public android.telephony.NetworkScan requestNetworkScan(int arg, android.telephony.NetworkScanRequest arg2, java.util.concurrent.Executor executor, android.telephony.TelephonyScanManager.NetworkScanCallback callback) {
        executor.execute(() -> { callback.onResults(java.util.Collections.emptyList()); callback.onComplete(); });
        return null;
    }

    public void sendDialerSpecialCode(String arg) {
    }

    public String sendEnvelopeWithStatus(String arg) {
        return null;
    }

    public void sendUssdRequest(String arg, android.telephony.TelephonyManager.UssdResponseCallback callback, android.os.Handler handler) {
        if (callback == null) {
            return;
        }
        Runnable reply = () -> callback.onReceiveUssdResponseFailed(this, arg, USSD_ERROR_SERVICE_UNAVAIL);
        if (handler != null) {
            handler.post(reply);
        } else {
            reply.run();
        }
    }

    public void sendVisualVoicemailSms(String arg, int arg2, String arg3, android.app.PendingIntent arg4) {
    }

    public void setAllowedNetworkTypesForReason(int arg, long arg2) {
    }

    public void setCallComposerStatus(int arg) {
    }

    public void setDataEnabled(boolean arg) {
    }

    public void setDataEnabledForReason(int arg, boolean arg2) {
    }

    public int setForbiddenPlmns(java.util.List<String> arg) {
        return 0;
    }

    public boolean setLine1NumberForDisplay(String arg, String arg2) {
        return false;
    }

    public void setNetworkSelectionModeAutomatic() {
    }

    public boolean setNetworkSelectionModeManual(String arg, boolean arg2) {
        return false;
    }

    public boolean setNetworkSelectionModeManual(String arg, boolean arg2, int arg3) {
        return false;
    }

    public boolean setOperatorBrandOverride(String arg) {
        return false;
    }

    public boolean setPreferredNetworkTypeToGlobal() {
        return false;
    }

    public void setPreferredOpportunisticDataSubscription(int arg, boolean arg2, java.util.concurrent.Executor executor, java.util.function.Consumer<Integer> consumer) {
        executor.execute(() -> consumer.accept(SET_OPPORTUNISTIC_SUB_NO_OPPORTUNISTIC_SUB_AVAILABLE));
    }

    public void setSignalStrengthUpdateRequest(android.telephony.SignalStrengthUpdateRequest arg) {
    }

    public void setVisualVoicemailSmsFilterSettings(android.telephony.VisualVoicemailSmsFilterSettings arg) {
    }

    public boolean setVoiceMailNumber(String arg, String arg2) {
        return false;
    }

    public void setVoicemailRingtoneUri(android.telecom.PhoneAccountHandle arg, android.net.Uri arg2) {
    }

    public void setVoicemailVibrationEnabled(android.telecom.PhoneAccountHandle arg, boolean arg2) {
    }

    public void switchMultiSimConfig(int arg) {
    }

    public void unregisterTelephonyCallback(android.telephony.TelephonyCallback callback) {
    }

    public void updateAvailableNetworks(java.util.List<android.telephony.AvailableNetworkInfo> arg, java.util.concurrent.Executor executor, java.util.function.Consumer<Integer> consumer) {
        executor.execute(() -> consumer.accept(UPDATE_AVAILABLE_NETWORKS_SERVICE_IS_DISABLED));
    }

    public void uploadCallComposerPicture(java.io.InputStream arg, String arg2, java.util.concurrent.Executor executor, android.os.OutcomeReceiver<android.os.ParcelUuid, android.telephony.TelephonyManager.CallComposerException> receiver) {
        if (receiver == null) {
            return;
        }
        Runnable reply = () -> receiver.onError(new CallComposerException(
                CallComposerException.ERROR_NETWORK_UNAVAILABLE, null));
        if (executor != null) {
            executor.execute(reply);
        } else {
            reply.run();
        }
    }

    public void uploadCallComposerPicture(java.nio.file.Path arg, String arg2, java.util.concurrent.Executor executor, android.os.OutcomeReceiver<android.os.ParcelUuid, android.telephony.TelephonyManager.CallComposerException> receiver) {
        if (receiver == null) {
            return;
        }
        Runnable reply = () -> receiver.onError(new CallComposerException(
                CallComposerException.ERROR_NETWORK_UNAVAILABLE, null));
        if (executor != null) {
            executor.execute(reply);
        } else {
            reply.run();
        }
    }

    public abstract static class UssdResponseCallback {
        public UssdResponseCallback() {
        }

        public void onReceiveUssdResponse(android.telephony.TelephonyManager manager,
                String ussdRequest, CharSequence response) {
        }

        public void onReceiveUssdResponseFailed(android.telephony.TelephonyManager manager,
                String ussdRequest, int failureCode) {
        }
    }

    public abstract static class CellInfoCallback {
        public static final int ERROR_TIMEOUT = 1;
        public static final int ERROR_MODEM_ERROR = 2;

        public CellInfoCallback() {
        }

        public abstract void onCellInfo(java.util.List<android.telephony.CellInfo> cellInfo);

        public void onError(int errorCode, Throwable detail) {
            onCellInfo(java.util.Collections.emptyList());
        }
    }

    public static class NetworkSlicingException extends Exception {
        private final int mErrorCode;

        NetworkSlicingException() {
            mErrorCode = 0;
        }

        @Override
        public String toString() {
            switch (mErrorCode) {
                case 1:
                    return "ERROR_TIMEOUT";
                case 2:
                    return "ERROR_MODEM_ERROR";
                default:
                    return "UNDEFINED";
            }
        }
    }

    public static class CallComposerException extends Exception {
        public static final int ERROR_UNKNOWN = 0;
        public static final int ERROR_REMOTE_END_CLOSED = 1;
        public static final int ERROR_FILE_TOO_LARGE = 2;
        public static final int ERROR_AUTHENTICATION_FAILED = 3;
        public static final int ERROR_INPUT_CLOSED = 4;
        public static final int ERROR_IO_EXCEPTION = 5;
        public static final int ERROR_NETWORK_UNAVAILABLE = 6;

        private final int mErrorCode;
        private final java.io.IOException mIOException;

        public CallComposerException(int errorCode, java.io.IOException ioException) {
            mErrorCode = errorCode;
            mIOException = ioException;
        }

        public int getErrorCode() {
            return mErrorCode;
        }

        public java.io.IOException getIOException() {
            return mIOException;
        }
    }

    public class ModemErrorException extends NetworkSlicingException {
        ModemErrorException() {
        }
    }

    public class TimeoutException extends NetworkSlicingException {
        TimeoutException() {
        }
    }
}
