/* Pan Tilt Zoom ONVIF implementation
 *
 * Copyright 2022 Jonatã Bolzan Loss <jonata@jonata.org>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <qt-wrappers.hpp>
#include "ptz-onvif.hpp"
#include "ptz-onvif-discovery.hpp"
#include "ptz.h"
#include <QtXml/QDomDocument>
#include <QXmlStreamWriter>
#include <QRegularExpression>
#include <QTimeZone>

QNetworkReply *PTZOnvif::sendRequest(QString url, QString req)
{
	if (url.isEmpty()) {
		/* Happens when an operation fires before GetCapabilities has
		 * populated the per-service XAddrs (e.g. the camera was added
		 * with an unreachable host). Quietly drop instead of letting
		 * Qt spam "Protocol \"\" is unknown" once per command. */
		return nullptr;
	}
	QNetworkRequest request(url);
	request.setHeader(QNetworkRequest::ContentTypeHeader, "application/soap+xml; charset=utf-8");
	/* Surface failures in seconds instead of waiting on the OS TCP
	 * timeout (~2 min). 10s is generous for an ONVIF SOAP exchange. */
	request.setTransferTimeout(10000);
	/* Authentication is carried in the SOAP envelope via WS-Security
	 * UsernameToken (see writeHeader). If a camera actually demands HTTP
	 * Digest, authRequired() supplies it on demand. Sending a Basic
	 * Authorization header unconditionally caused some firmwares to
	 * reject the request as ambiguous. */
	return m_networkManager.post(request, req.toUtf8());
}

void PTZOnvif::authRequired(QNetworkReply *, QAuthenticator *authenticator)
{
	authenticator->setUser(username);
	authenticator->setPassword(password);
}

const QString nsXmlSchema("http://www.w3.org/2001/XMLSchema");                  //xsd
const QString nsXmlSchemaInstance("http://www.w3.org/2001/XMLSchema-instance"); //xsi
const QString nsSoapEnvelope("http://www.w3.org/2003/05/soap-envelope");        //SOAP-ENV
const QString nsSoapEncoding("http://www.w3.org/2003/05/soap-encoding");        //SOAP-ENC
const QString nsAddressing("http://www.w3.org/2005/08/addressing");             //wsa5
const QString nsOnvifSchema("http://www.onvif.org/ver10/schema");               //tt
const QString nsOnvifDevice("http://www.onvif.org/ver10/device/wsdl");          //tds
const QString nsOnvifMedia("http://www.onvif.org/ver10/media/wsdl");            //trt
const QString nsOnvifPtz("http://www.onvif.org/ver20/ptz/wsdl");                //tptz
const QString nsWssSecext("http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd");   //wsse
const QString nsWssUtility("http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd"); //wsu
const QString nsWssPasswordDigest(
	"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest");

static void writeStartOnvifDocument(QXmlStreamWriter &s)
{
	s.setAutoFormatting(true);
	s.setAutoFormattingIndent(1);
	s.writeStartDocument();
	s.writeNamespace(nsSoapEnvelope, "SOAP-ENV");
	s.writeNamespace(nsSoapEncoding, "SOAP-ENC");
	s.writeNamespace(nsAddressing, "wsa5");
	s.writeNamespace(nsXmlSchemaInstance, "xsi");
	s.writeNamespace(nsXmlSchema, "xsd");
	s.writeNamespace(nsOnvifSchema, "tt");
	s.writeNamespace(nsOnvifDevice, "tds");
	s.writeNamespace(nsOnvifMedia, "trt");
	s.writeNamespace(nsOnvifPtz, "tptz");
	s.writeNamespace(nsWssSecext, "wsse");
	s.writeNamespace(nsWssUtility, "wsu");
}

void PTZOnvif::writeHeader(QXmlStreamWriter &s, const QString action = "")
{
	QUuid nonce = QUuid::createUuid();
	QString nonce64 = nonce.toByteArray().toBase64();
	/* Adjust by the per-camera clock offset so cameras with bad NTP
	 * don't reject our WS-Security timestamp. */
	auto timestamp = QDateTime::currentDateTimeUtc().addSecs(m_timeOffsetSecs).toString(Qt::ISODate);
	auto token = nonce.toString() + timestamp + password;
	QCryptographicHash hash(QCryptographicHash::Sha1);
	hash.addData(token.toUtf8());
	QString hashTokenBase64 = hash.result().toBase64();

	s.writeStartElement(nsSoapEnvelope, "Header");
	if (action != "") {
		s.writeStartElement(nsAddressing, "Action");
		s.writeAttribute(nsSoapEnvelope, "mustUnderstand", "1");
		s.writeCharacters(action);
		s.writeEndElement(); // Action
	}
	s.writeStartElement(nsWssSecext, "Security");
	s.writeAttribute(nsSoapEnvelope, "mustUnderstand", "1");
	s.writeStartElement(nsWssSecext, "UsernameToken");
	s.writeTextElement(nsWssSecext, "Username", username);
	s.writeStartElement(nsWssSecext, "Password");
	s.writeAttribute("Type", nsWssPasswordDigest);
	s.writeCharacters(hashTokenBase64);
	s.writeEndElement(); // Password
	s.writeStartElement(nsWssSecext, "Nonce");
	s.writeAttribute("EncodingType", nsWssPasswordDigest);
	s.writeCharacters(nonce64);
	s.writeEndElement(); // Nonce
	s.writeTextElement(nsWssUtility, "Created", timestamp);
	s.writeEndElement(); // UsernameToken
	s.writeEndElement(); // Security
	s.writeEndElement(); // Header
}

static void writePanTilt(QXmlStreamWriter &s, double pan, double tilt)
{
	s.writeEmptyElement(nsOnvifSchema, "PanTilt");
	s.writeAttribute("x", QString::number(pan));
	s.writeAttribute("y", QString::number(tilt));
}

static void writeZoom(QXmlStreamWriter &s, double zoom)
{
	s.writeEmptyElement(nsOnvifSchema, "Zoom");
	s.writeAttribute("x", QString::number(zoom));
}

void PTZOnvif::genericMove(QString movetype, QString property, double x, double y, double z, bool panTilt,
			   bool zoomAxis)
{
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifPtz + "/" + movetype);
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifPtz, movetype);
	s.writeTextElement(nsOnvifPtz, "ProfileToken", m_selectedMedia.token);
	s.writeStartElement(nsOnvifPtz, property);
	if (panTilt)
		writePanTilt(s, x, y);
	if (zoomAxis)
		writeZoom(s, z);
	s.writeEndElement(); // property
	s.writeEndElement(); // movetype
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_PTZAddress, msg);
}

void PTZOnvif::continuousMove(double x, double y, double z)
{
	genericMove("ContinuousMove", "Velocity", x, y, z);
}

void PTZOnvif::absoluteMove(double x, double y, double z, bool panTilt, bool zoomAxis)
{
	genericMove("AbsoluteMove", "Position", x, y, z, panTilt, zoomAxis);
	pollStatusSoon();
}

void PTZOnvif::relativeMove(double x, double y, double z)
{
	genericMove("RelativeMove", "Translation", x, y, z);
	pollStatusSoon();
}

void PTZOnvif::stop()
{
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifPtz + "/" + "Stop");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifPtz, "Stop");
	s.writeTextElement(nsOnvifPtz, "ProfileToken", m_selectedMedia.token);
	s.writeTextElement(nsOnvifPtz, "PanTilt", "true");
	s.writeTextElement(nsOnvifPtz, "Zoom", "true");
	s.writeEndElement(); // movetype
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_PTZAddress, msg);
}

void PTZOnvif::goToHomePosition()
{
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifPtz + "/" + "GotoHomePosition");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifPtz, "GotoHomePosition");
	s.writeTextElement(nsOnvifPtz, "ProfileToken", m_selectedMedia.token);
	s.writeEndElement(); // GotoHomePosition
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_PTZAddress, msg);
	pollStatusSoon();
}

void PTZOnvif::pantilt_set_home()
{
	if (m_selectedMedia.token.isEmpty())
		return;
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifPtz + "/" + "SetHomePosition");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifPtz, "SetHomePosition");
	s.writeTextElement(nsOnvifPtz, "ProfileToken", m_selectedMedia.token);
	s.writeEndElement(); // SetHomePosition
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_PTZAddress, msg);
}

PTZDevice::CameraPresets PTZOnvif::cameraPresets() const
{
	CameraPresets camera;
	camera.available = true;
	/* It names its presets, and says what it has */
	camera.namesOnCamera = true;
	camera.enumerable = true;
	return camera;
}

/* A request to the camera about preset `token`, in the PTZ service */
void PTZOnvif::presetRequest(const QString &operation, const QString &token, const QString &name)
{
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifPtz + "/" + operation);
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifPtz, operation);
	s.writeTextElement(nsOnvifPtz, "ProfileToken", m_selectedMedia.token);
	if (!name.isEmpty())
		s.writeTextElement(nsOnvifPtz, "PresetName", name);
	if (!token.isEmpty())
		s.writeTextElement(nsOnvifPtz, "PresetToken", token);
	s.writeEndElement(); // operation
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_PTZAddress, msg);
}

/* The camera makes the token, in its answer, which is what completes the request: or a
 * fault, or the end of a wait that is not for long. Nothing waits for it here. */
bool PTZOnvif::cameraPresetCreate(const QString &request, const QString &name)
{
	m_creates.append({request, name});
	startNextCreate();
	return true;
}

void PTZOnvif::startNextCreate()
{
	if (m_createInFlight || m_creates.isEmpty())
		return;
	m_createInFlight = true;
	presetRequest("SetPreset", QString(), m_creates.first().name);
	m_createTimer.start(5000);
}

/* `token` is the camera's, or "" if it made no preset */
void PTZOnvif::completeCreate(const QString &token)
{
	if (!m_createInFlight || m_creates.isEmpty())
		return;
	m_createTimer.stop();
	m_createInFlight = false;
	CreateRequest done = m_creates.takeFirst();
	cameraPresetCreated(done.request, token);
	startNextCreate();
}

void PTZOnvif::cameraPresetSave(const QString &key)
{
	/* SetPreset on a token the camera has replaces where it goes. The name is
	 * the camera's, so it is given again, as it may otherwise be cleared. */
	QString name;
	for (const auto &entry : m_cameraPresets)
		if (entry.first == key)
			name = entry.second;
	presetRequest("SetPreset", key, name);
}

void PTZOnvif::cameraPresetRename(const QString &key, const QString &name)
{
	presetRequest("SetPreset", key, name);
}

void PTZOnvif::cameraPresetDelete(const QString &key)
{
	presetRequest("RemovePreset", key);
}

void PTZOnvif::cameraPresetRecall(const QString &key)
{
	presetRequest("GotoPreset", key);
}

void PTZOnvif::cameraPresetRefresh()
{
	getPresets();
}

void PTZOnvif::getPresets()
{
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifPtz + "/" + "GetPresets");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifPtz, "GetPresets");
	s.writeTextElement(nsOnvifPtz, "ProfileToken", m_selectedMedia.token);
	s.writeEndElement(); // movetype
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_PTZAddress, msg);
}

void PTZOnvif::getStatus()
{
	if (m_PTZAddress.isEmpty() || m_selectedMedia.token.isEmpty())
		return;
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifPtz + "/" + "GetStatus");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifPtz, "GetStatus");
	s.writeTextElement(nsOnvifPtz, "ProfileToken", m_selectedMedia.token);
	s.writeEndElement(); // GetStatus
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_PTZAddress, msg);
}

void PTZOnvif::handleResponse(QString response)
{
	/* Some firmwares emit unescaped '&' in URI text content (notably in
	 * GetStreamUri responses with `&channel=`/`&protocol=`). That's
	 * invalid XML and Qt's QDomDocument rejects the whole document.
	 * Replace any bare '&' not starting a known entity with '&amp;'. */
	static const QRegularExpression ampFix(QStringLiteral("&(?!(?:amp|lt|gt|quot|apos|#[0-9]+|#x[0-9a-fA-F]+);)"));
	response.replace(ampFix, "&amp;");

	QDomDocument doc;
	QDomNodeList nl;

#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
	QDomDocument::ParseOptions options = QDomDocument::ParseOption::UseNamespaceProcessing;
	doc.setContent(QAnyStringView(response), options);
#else
	doc.setContent(response, true);
#endif

	nl = doc.elementsByTagNameNS(nsOnvifDevice, "GetSystemDateAndTimeResponse");
	for (int i = 0; i < nl.length(); i++)
		handleGetSystemDateAndTimeResponse(nl.at(i));
	nl = doc.elementsByTagNameNS(nsOnvifDevice, "GetCapabilitiesResponse");
	for (int i = 0; i < nl.length(); i++)
		handleGetCapabilitiesResponse(nl.at(i));
	nl = doc.elementsByTagNameNS(nsOnvifMedia, "GetProfilesResponse");
	for (int i = 0; i < nl.length(); i++)
		handleGetProfilesResponse(nl.at(i));
	handleGetPresetsResponse(doc);
	handleSetPresetResponse(doc);
	nl = doc.elementsByTagNameNS(nsOnvifPtz, "GetStatusResponse");
	for (int i = 0; i < nl.length(); i++)
		handleGetStatusResponse(nl.at(i));
}

void PTZOnvif::pollStatusSoon()
{
	for (int delay_ms : {500, 2000})
		QTimer::singleShot(delay_ms, this, [this]() {
			if (isConnected())
				getStatus();
		});
}

/* ONVIF reports the position in the units the movement API uses (pan and
 * tilt in [-1, 1], zoom in [0, 1]) as long as the camera uses the generic
 * coordinate spaces, which setPosition() clamps to */
void PTZOnvif::handleGetStatusResponse(QDomNode node)
{
	auto statusEl = node.toElement().firstChildElement("PTZStatus", nsOnvifPtz);
	if (statusEl.isNull())
		return;
	auto posEl = statusEl.firstChildElement("Position", nsOnvifSchema);
	if (posEl.isNull())
		return;
	bool changed = false;
	auto ptEl = posEl.firstChildElement("PanTilt", nsOnvifSchema);
	if (!ptEl.isNull()) {
		changed |= setPosition("pan", ptEl.attribute("x").toDouble());
		changed |= setPosition("tilt", ptEl.attribute("y").toDouble());
	}
	auto zoomEl = posEl.firstChildElement("Zoom", nsOnvifSchema);
	if (!zoomEl.isNull())
		changed |= setPosition("zoom", zoomEl.attribute("x").toDouble());
	ptz_debug("status: pan=%.3f tilt=%.3f zoom=%.3f", obs_data_get_double(state, "pan"),
		  obs_data_get_double(state, "tilt"), obs_data_get_double(state, "zoom"));
	if (changed)
		notifyStateChanged();
}

void PTZOnvif::handleGetSystemDateAndTimeResponse(QDomNode node)
{
	auto sysEl = node.toElement().firstChildElement("SystemDateAndTime", nsOnvifDevice);
	auto utcEl = sysEl.firstChildElement("UTCDateTime", nsOnvifSchema);
	if (!utcEl.isNull()) {
		auto dateEl = utcEl.firstChildElement("Date", nsOnvifSchema);
		auto timeEl = utcEl.firstChildElement("Time", nsOnvifSchema);
		int y = dateEl.firstChildElement("Year", nsOnvifSchema).text().toInt();
		int mo = dateEl.firstChildElement("Month", nsOnvifSchema).text().toInt();
		int d = dateEl.firstChildElement("Day", nsOnvifSchema).text().toInt();
		int h = timeEl.firstChildElement("Hour", nsOnvifSchema).text().toInt();
		int mi = timeEl.firstChildElement("Minute", nsOnvifSchema).text().toInt();
		int se = timeEl.firstChildElement("Second", nsOnvifSchema).text().toInt();
		/* Construct as local-naive then re-anchor to UTC. The
		 * (QDate, QTime, Qt::TimeSpec) constructor was deprecated in
		 * Qt 6.5 (MSVC -Werror flags it); setTimeZone(QTimeZone::utc())
		 * does the same thing and is portable back to Qt 5.2. */
		QDateTime cameraTime(QDate(y, mo, d), QTime(h, mi, se));
		cameraTime.setTimeZone(QTimeZone::utc());
		if (cameraTime.isValid()) {
			m_timeOffsetSecs = QDateTime::currentDateTimeUtc().secsTo(cameraTime);
			if (m_timeOffsetSecs > 60 || m_timeOffsetSecs < -60)
				ptz_info("camera clock offset %lld s; adjusting WS-Security timestamps",
					 (long long)m_timeOffsetSecs);
		}
	}
	ensureCapabilitiesRequested();
}

void PTZOnvif::handleSetPresetResponse(QDomDocument &doc)
{
	if (!m_createInFlight)
		return;
	auto nl = doc.elementsByTagNameNS(nsOnvifPtz, "SetPresetResponse");
	if (nl.isEmpty())
		return;
	auto tokenNodes = nl.at(0).toElement().elementsByTagNameNS(nsOnvifPtz, "PresetToken");
	if (tokenNodes.isEmpty())
		return;
	completeCreate(tokenNodes.at(0).toElement().text().trimmed());
}

/* Rewrite the host portion of a camera-reported service XAddr to whatever
 * host the user configured. Some firmwares (Xiongmai/hsoap is the canonical
 * offender) advertise their static/DHCP IP for every service even when the
 * device is actually being reached through a different IP/route. Trusting
 * those values verbatim leaves us trying to connect to an unreachable host
 * once we move from the device service to media/ptz/imaging. */
static QString rewriteXAddrHost(const QString &xaddr, const QString &knownHost)
{
	if (xaddr.isEmpty() || knownHost.isEmpty())
		return xaddr;
	QUrl url(xaddr.trimmed());
	if (!url.isValid())
		return xaddr;
	if (url.host() == knownHost)
		return xaddr;
	url.setHost(knownHost);
	return url.toString();
}

void PTZOnvif::handleGetCapabilitiesResponse(QDomNode node)
{
	auto responseElement = node.toElement();
	auto pl = responseElement.elementsByTagNameNS(nsOnvifSchema, "PTZ");
	for (int i = 0; i < pl.length(); i++) {
		auto e = pl.at(i).toElement();
		m_PTZAddress = rewriteXAddrHost(e.firstChildElement("XAddr", nsOnvifSchema).text(), effectiveHost());
	}

	pl = responseElement.elementsByTagNameNS(nsOnvifSchema, "Media");
	for (int i = 0; i < pl.length(); i++) {
		auto e = pl.at(i).toElement();
		m_mediaXAddr = rewriteXAddrHost(e.firstChildElement("XAddr", nsOnvifSchema).text(), effectiveHost());
	}

	/* Imaging service hosts focus and white balance controls. Optional. */
	pl = responseElement.elementsByTagNameNS(nsOnvifSchema, "Imaging");
	for (int i = 0; i < pl.length(); i++) {
		auto e = pl.at(i).toElement();
		m_imagingXAddr = rewriteXAddrHost(e.firstChildElement("XAddr", nsOnvifSchema).text(), effectiveHost());
	}
	getProfiles();
}

void PTZOnvif::handleGetProfilesResponse(QDomNode n)
{
	m_mediaProfiles.clear();
	auto pl = n.toElement().elementsByTagNameNS(nsOnvifMedia, "Profiles");
	for (int i = 0; i < pl.length(); i++) {
		MediaProfile pro;
		auto e = pl.at(i).toElement();
		pro.token = e.attribute("token");
		pro.name = e.firstChildElement("Name", nsOnvifSchema).text();
		/* The Imaging service is keyed by VideoSourceToken (not profile
		 * token), so grab it from the VideoSourceConfiguration. */
		auto vsCfg = e.firstChildElement("VideoSourceConfiguration", nsOnvifSchema);
		if (!vsCfg.isNull()) {
			auto src = vsCfg.firstChildElement("SourceToken", nsOnvifSchema);
			if (!src.isNull())
				pro.videoSourceToken = src.text().trimmed();
		}
		m_mediaProfiles.push_back(pro);
	}
	if (m_mediaProfiles.isEmpty()) {
		getPresets();
		return;
	}
	/* Prefer the profile token the user selected last time, if it still
	 * exists on the camera; otherwise fall back to the first one. */
	m_selectedMedia = m_mediaProfiles.first();
	if (!m_savedProfileToken.isEmpty()) {
		for (const auto &p : m_mediaProfiles) {
			if (p.token == m_savedProfileToken) {
				m_selectedMedia = p;
				break;
			}
		}
	}
	persist();
	getPresets();
	applyImagingIfPending();
	featuresChanged();
}

void PTZOnvif::handleGetPresetsResponse(QDomDocument &doc)
{
	if (doc.elementsByTagNameNS(nsOnvifPtz, "GetPresetsResponse").isEmpty())
		return;
	QList<QPair<QString, QString>> presets;
	QDomNodeList nodes = doc.elementsByTagNameNS(nsOnvifPtz, "Preset");
	for (int i = 0; i < nodes.length(); i++) {
		auto node = nodes.at(i).toElement();
		QString token = node.attribute("token");
		if (token == "")
			continue;
		auto child = node.firstChildElement("Name", nsOnvifSchema);
		presets.append({token, child.text()});
	}
	setCameraPresets(presets);
}

const QString nsOnvifImaging("http://www.onvif.org/ver20/imaging/wsdl"); //timg

void PTZOnvif::imagingFocusMove(double speed)
{
	if (m_imagingXAddr.isEmpty() || m_selectedMedia.videoSourceToken.isEmpty())
		return;
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeNamespace(nsOnvifImaging, "timg");
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifImaging + "/Move");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifImaging, "Move");
	s.writeTextElement(nsOnvifImaging, "VideoSourceToken", m_selectedMedia.videoSourceToken);
	s.writeStartElement(nsOnvifImaging, "Focus");
	s.writeStartElement(nsOnvifSchema, "Continuous");
	s.writeTextElement(nsOnvifSchema, "Speed", QString::number(speed));
	s.writeEndElement(); // Continuous
	s.writeEndElement(); // Focus
	s.writeEndElement(); // Move
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_imagingXAddr, msg);
}

void PTZOnvif::imagingFocusStop()
{
	if (m_imagingXAddr.isEmpty() || m_selectedMedia.videoSourceToken.isEmpty())
		return;
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeNamespace(nsOnvifImaging, "timg");
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifImaging + "/Stop");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifImaging, "Stop");
	s.writeTextElement(nsOnvifImaging, "VideoSourceToken", m_selectedMedia.videoSourceToken);
	s.writeEndElement(); // Stop
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_imagingXAddr, msg);
}

void PTZOnvif::imagingSetAutoFocus(bool autoFocus)
{
	if (m_imagingXAddr.isEmpty() || m_selectedMedia.videoSourceToken.isEmpty())
		return;
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeNamespace(nsOnvifImaging, "timg");
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifImaging + "/SetImagingSettings");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifImaging, "SetImagingSettings");
	s.writeTextElement(nsOnvifImaging, "VideoSourceToken", m_selectedMedia.videoSourceToken);
	s.writeStartElement(nsOnvifImaging, "ImagingSettings");
	s.writeStartElement(nsOnvifSchema, "Focus");
	s.writeTextElement(nsOnvifSchema, "AutoFocusMode", autoFocus ? "AUTO" : "MANUAL");
	s.writeEndElement(); // Focus
	s.writeEndElement(); // ImagingSettings
	s.writeEndElement(); // SetImagingSettings
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_imagingXAddr, msg);
}

void PTZOnvif::imagingSetWhiteBalance(const QString &mode)
{
	if (m_imagingXAddr.isEmpty() || m_selectedMedia.videoSourceToken.isEmpty() || mode.isEmpty())
		return;
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeNamespace(nsOnvifImaging, "timg");
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s, nsOnvifImaging + "/SetImagingSettings");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifImaging, "SetImagingSettings");
	s.writeTextElement(nsOnvifImaging, "VideoSourceToken", m_selectedMedia.videoSourceToken);
	s.writeStartElement(nsOnvifImaging, "ImagingSettings");
	s.writeStartElement(nsOnvifSchema, "WhiteBalance");
	s.writeTextElement(nsOnvifSchema, "Mode", mode);
	s.writeEndElement(); // WhiteBalance
	s.writeEndElement(); // ImagingSettings
	s.writeEndElement(); // SetImagingSettings
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	sendRequest(m_imagingXAddr, msg);
}

void PTZOnvif::applyImagingIfPending()
{
	if (!m_imagingDirty)
		return;
	if (m_imagingXAddr.isEmpty() || m_selectedMedia.videoSourceToken.isEmpty())
		return; /* try again once we're properly connected */
	if (!m_wbMode.isEmpty())
		imagingSetWhiteBalance(m_wbMode);
	m_imagingDirty = false;
}

void PTZOnvif::getSystemDateAndTime()
{
	/* GetSystemDateAndTime is required by the ONVIF spec to work without
	 * authentication, so we send a bare envelope (no WS-Security header).
	 * Use the response to align our WS-Security timestamps to the camera
	 * clock before any authenticated request goes out. */
	const QString hostformat("http://%1:%2/onvif/device_service");
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeEmptyElement(nsOnvifDevice, "GetSystemDateAndTime");
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	m_initReply = sendRequest(hostformat.arg(effectiveHost()).arg(port), msg);
}

void PTZOnvif::getCapabilities()
{
	const QString hostformat("http://%1:%2/onvif/device_service");
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s);
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeStartElement(nsOnvifDevice, "GetCapabilities");
	s.writeTextElement(nsOnvifDevice, "Category", "All");
	s.writeEndElement(); // movetype
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	m_initReply = sendRequest(hostformat.arg(effectiveHost()).arg(port), msg);
}

void PTZOnvif::ensureCapabilitiesRequested()
{
	if (m_capabilitiesRequested)
		return;
	m_capabilitiesRequested = true;
	getCapabilities();
}

void PTZOnvif::getProfiles()
{
	QString msg;
	QXmlStreamWriter s(&msg);
	writeStartOnvifDocument(s);
	s.writeStartElement(nsSoapEnvelope, "Envelope");
	writeHeader(s);
	s.writeStartElement(nsSoapEnvelope, "Body");
	s.writeEmptyElement(nsOnvifMedia, "GetProfiles");
	s.writeEndElement(); // Body
	s.writeEndElement(); // Envelope
	s.writeEndDocument();
	m_initReply = sendRequest(m_mediaXAddr, msg);
}

void PTZOnvif::requestFinished(QNetworkReply *reply)
{
	auto statusCodeV = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

	m_isBusy = false;
	if (reply->error() > 0) {
		ptz_info("request error; message: %s, code: %i", QT_TO_UTF8(reply->errorString()), statusCodeV);
		/* A camera that refuses a new preset, as when it has no room, says so
		 * with a SOAP fault: there is no token to wait for */
		if (m_createInFlight && reply->readAll().contains("Fault"))
			completeCreate(QString());
		++m_consecutiveFailures;
		if (m_consecutiveFailures >= 3 && isConnected())
			setConnected(false);
		/* If the very first request (GetSystemDateAndTime) fails we
		 * still need to try GetCapabilities; otherwise the device
		 * stays in a permanently un-initialized state. */
		ensureCapabilitiesRequested();
	} else {
		m_consecutiveFailures = 0;
		if (!isConnected())
			setConnected(true);
		handleResponse(reply->readAll());
	}
	sendDrive();
}

PTZOnvif::PTZOnvif(OBSData config, obs_source_t *source) : PTZDevice(config, source)
{
	/* requestFinished() reads the reply, nothing keeps it after that */
	m_networkManager.setAutoDeleteReplies(true);
	// for digest authenticaton request
	connect(&m_networkManager, &QNetworkAccessManager::authenticationRequired, this, &PTZOnvif::authRequired);
	connect(&m_networkManager, &QNetworkAccessManager::finished, this, &PTZOnvif::requestFinished);
	/* A camera that never answers SetPreset has made no preset */
	m_createTimer.setSingleShot(true);
	connect(&m_createTimer, &QTimer::timeout, this, [this]() { completeCreate(QString()); });
	m_statusTimer.setInterval(5000);
	connect(&m_statusTimer, &QTimer::timeout, this, [this]() {
		/* When connected, keep position fresh; when disconnected and
		 * we've already passed the initial connect, retry from
		 * GetSystemDateAndTime so a rebooted camera that may have
		 * changed profile tokens / service URLs re-initializes cleanly. */
		if (isConnected() && !m_PTZAddress.isEmpty() && !m_selectedMedia.token.isEmpty()) {
			getStatus();
		} else if (!m_initReply) {
			m_capabilitiesRequested = false;
			m_timeOffsetSecs = 0;
			getSystemDateAndTime();
		}
	});
	m_statusTimer.start();
	update(config);
}

void PTZOnvif::connectCamera()
{
	m_capabilitiesRequested = false;
	m_timeOffsetSecs = 0;
	m_consecutiveFailures = 0;
	getSystemDateAndTime();
}

void PTZOnvif::moveDrive(OBSData speeds)
{
	for (obs_data_item_t *item = obs_data_first(speeds); item; obs_data_item_next(&item))
		m_drivePending += QString::fromUtf8(obs_data_item_get_name(item));
	sendDrive();
}

/* Pan, tilt and zoom go in one request, which waits for the last to be answered */
void PTZOnvif::sendDrive()
{
	const double pan_speed = speed("pan"), tilt_speed = speed("tilt"), zoom_speed = speed("zoom");
	/* Follow the position closely only while it is moving, and read it once
	 * more as it stops, for where it ended up */
	const bool moving = pan_speed != 0.0 || tilt_speed != 0.0 || zoom_speed != 0.0;
	const int interval = moving ? 500 : 5000;
	if (m_statusTimer.interval() != interval) {
		m_statusTimer.setInterval(interval);
		if (!moving)
			pollStatusSoon();
	}

	const bool pantiltzoom = m_drivePending.contains("pan") || m_drivePending.contains("tilt") ||
				 m_drivePending.contains("zoom");
	if (pantiltzoom) {
		if (!moving) {
			m_drivePending -= {"pan", "tilt", "zoom"};
			stop();
		} else if (!m_isBusy) {
			m_isBusy = true;
			m_drivePending -= {"pan", "tilt", "zoom"};
			continuousMove(pan_speed * m_speed_boost, tilt_speed * m_speed_boost,
				       zoom_speed * m_speed_boost);
		}
	}
	if (m_drivePending.remove("focus")) {
		if (speed("focus") == 0.0)
			imagingFocusStop();
		else
			imagingFocusMove(speed("focus") * m_speed_boost);
	}
}

/* Focus is in the imaging service, which a camera needn't have, so it can
 * only be told once the camera has said whether it does */
PTZDevice::Features PTZOnvif::features() const
{
	Features features = Pan | Tilt | Zoom | PanAbs | TiltAbs | PanRel | TiltRel | ZoomAbs | Home | HomeSet |
			    Presets;
	if (!m_imagingXAddr.isEmpty() && !m_selectedMedia.videoSourceToken.isEmpty())
		features |= Focus | AutoFocus;
	return features;
}

void PTZOnvif::set_autofocus(bool enabled)
{
	imagingSetAutoFocus(enabled);
}

/* Pan, tilt and zoom in one request: an axis left out is left where it is */
void PTZOnvif::moveAbs(OBSData positions)
{
	bool panTilt = obs_data_has_user_value(positions, "pan") || obs_data_has_user_value(positions, "tilt");
	bool zoom = obs_data_has_user_value(positions, "zoom");
	if (panTilt || zoom)
		absoluteMove(obs_data_get_double(positions, "pan"), obs_data_get_double(positions, "tilt"),
			     obs_data_get_double(positions, "zoom"), panTilt, zoom);
}

void PTZOnvif::moveRel(OBSData distances)
{
	if (obs_data_has_user_value(distances, "pan") || obs_data_has_user_value(distances, "tilt") ||
	    obs_data_has_user_value(distances, "zoom"))
		relativeMove(obs_data_get_double(distances, "pan"), obs_data_get_double(distances, "tilt"),
			     obs_data_get_double(distances, "zoom"));
}

void PTZOnvif::pantilt_home()
{
	goToHomePosition();
}

void PTZOnvif::defaults(obs_data_t *config)
{
	PTZDevice::defaults(config);
	obs_data_set_default_int(config, "port", 80);
	obs_data_set_default_string(config, "username", "admin");
	obs_data_set_default_string(config, "password", "");
	obs_data_set_default_double(config, "speed_boost", 1.0);
	obs_data_set_default_string(config, "wb_mode", "");
}

void PTZOnvif::update(OBSData config)
{
	PTZDevice::update(config);
	host = obs_data_get_string(config, "host");
	m_sourceHost = parentSourceHost();
	port = (int)obs_data_get_int(config, "port");
	username = obs_data_get_string(config, "username");
	password = obs_data_get_string(config, "password");
	m_speed_boost = obs_data_get_double(config, "speed_boost");
	if (m_speed_boost <= 0.0)
		m_speed_boost = 1.0;
	m_savedProfileToken = obs_data_get_string(config, "profile_token");
	QString newWb = obs_data_get_string(config, "wb_mode");
	if (newWb != m_wbMode) {
		m_wbMode = newWb;
		m_imagingDirty = true;
	}
	connectCamera();
}

void PTZOnvif::onParentHostChanged(const QString &newHost)
{
	if (newHost == m_sourceHost)
		return;
	m_sourceHost = newHost;
	if (host.isEmpty())
		connectCamera();
}

void PTZOnvif::save(OBSData config) const
{
	PTZDevice::save(config);
	obs_data_set_string(config, "host", QT_TO_UTF8(host));
	obs_data_set_int(config, "port", port);
	obs_data_set_string(config, "username", QT_TO_UTF8(username));
	obs_data_set_string(config, "password", QT_TO_UTF8(password));
	obs_data_set_double(config, "speed_boost", m_speed_boost);
	obs_data_set_string(config, "wb_mode", QT_TO_UTF8(m_wbMode));
}

void PTZOnvif::saveDefaults(obs_data_t *settings) const
{
	/* Greyed-out text in a blank Host field: where it will connect instead */
	obs_data_set_default_string(settings, "host:placeholder", QT_TO_UTF8(m_sourceHost));
}

/* The profile the camera is using is the device's to choose, when none was
 * chosen, from what the camera has */
void PTZOnvif::persistState(obs_data_t *settings) const
{
	PTZDevice::persistState(settings);
	QString token = m_selectedMedia.token.isEmpty() ? m_savedProfileToken : m_selectedMedia.token;
	obs_data_set_string(settings, "profile_token", QT_TO_UTF8(token));
}

obs_properties_t *PTZOnvif::get_obs_properties()
{
	obs_properties_t *ptz_props = PTZDevice::get_obs_properties();
	obs_property_t *p = obs_properties_get(ptz_props, "interface");
	obs_properties_t *config = obs_property_group_content(p);
	obs_property_set_description(p, obs_module_text("PTZ.ONVIF.Protocol"));
	obs_properties_add_text(config, "host", obs_module_text("PTZ.Device.Hostname"), OBS_TEXT_DEFAULT);
	obs_properties_add_int(config, "port", obs_module_text("PTZ.Device.TCPPort"), 1, 65535, 1);
	obs_properties_add_text(config, "username", obs_module_text("PTZ.Device.Username"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(config, "password", obs_module_text("PTZ.Device.Password"), OBS_TEXT_PASSWORD);
	obs_properties_add_float_slider(config, "speed_boost", obs_module_text("PTZ.ONVIF.SpeedBoost"), 0.1, 10.0,
					0.01);
	obs_property_t *prof = obs_properties_add_list(config, "profile_token",
						       obs_module_text("PTZ.ONVIF.MediaProfile"), OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_STRING);
	if (m_mediaProfiles.isEmpty()) {
		obs_property_list_add_string(prof, obs_module_text("PTZ.ONVIF.NoProfilesYet"), "");
		obs_property_set_enabled(prof, false);
	} else {
		for (const auto &p : m_mediaProfiles) {
			QString label = p.name.isEmpty() ? p.token : p.name;
			obs_property_list_add_string(prof, QT_TO_UTF8(label), QT_TO_UTF8(p.token));
		}
	}

	/* Imaging: white balance mode. Cameras without an Imaging service
	 * simply ignore the request. */
	obs_property_t *wb = obs_properties_add_list(config, "wb_mode", obs_module_text("PTZ.WhiteBalance.Mode"),
						     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(wb, obs_module_text("PTZ.ONVIF.WbDefault"), "");
	obs_property_list_add_string(wb, obs_module_text("PTZ.WhiteBalance.Auto"), "AUTO");
	obs_property_list_add_string(wb, "Manual", "MANUAL");
	return ptz_props;
}

void ptz_onvif_register_filter()
{
	struct obs_source_info info = {};
	info.id = "ca.secretlab.obs-ptz.onvif";
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO;
	info.get_name = [](void *) -> const char * {
		return "ONVIF PTZ Control";
	};
	info.create = [](obs_data_t *, obs_source_t *source) -> void * {
		return ptz_filter_create(source, [source](OBSData config) -> PTZDevice * {
			return new PTZOnvif(config, source);
		});
	};
	info.destroy = ptz_filter_destroy;
	info.get_defaults = [](obs_data_t *settings) {
		ptz_filter_defaults_mark(settings);
		obs_data_set_default_string(settings, "type", "onvif");
		PTZOnvif::defaults(settings);
	};
	info.get_properties = ptz_filter_get_properties;
	info.update = ptz_filter_update;
	info.save = ptz_filter_save;
	info.filter_remove = ptz_filter_remove;
	info.icon_type = OBS_ICON_TYPE_CAMERA;
	info.filter_add = ptz_filter_add;
	obs_register_source(&info);
	/* And the hidden kind that finds devices for it */
	ptz_onvif_register_discovery();
}
