/* XMRig Proxy fork - donate target changed to QRL on fastpool.xyz.
 * Original copyright (c) 2018-2021 SChernykh   <https://github.com/SChernykh>
 * Original copyright (c) 2016-2021 XMRig       <https://github.com/xmrig>, <support@xmrig.com>
 *
 *   This program is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program. If not, see <http://www.gnu.org/licenses/>.
 */


#include "net/strategies/DonateStrategy.h"
#include "3rdparty/rapidjson/document.h"
#include "base/crypto/Algorithm.h"
#include "base/io/log/Log.h"
#include "base/io/log/Tags.h"
#include "base/kernel/interfaces/IStrategyListener.h"
#include "base/kernel/Platform.h"
#include "base/net/stratum/Client.h"
#include "core/config/Config.h"
#include "core/Controller.h"
#include "donate.h"
#include "proxy/Counters.h"
#include "proxy/StatsData.h"


namespace xmrig {


// ============================================================================
//  FORK SETTINGS - everything you may want to change is in this block.
//  (Fee percentage itself: kDefaultDonateLevel in src/donate.h, or the
//   --donate-level option / "donate-level" in config.json.)
// ============================================================================

// Pool: QRL (RandomX, rx/0) on fastpool.xyz. Also available: us.fastpool.xyz, sg.fastpool.xyz
static const char *kDonateHost     = "fastpool.xyz";

// Ports: 10107 = low CPU (diff 5000), 10108 = high CPU (diff 30000),
//        10109 = cloud/NiceHash (diff 205000), 10106 = SSL
static constexpr uint16_t kDonatePort = 10109;

// Your QRL address (starts with "Q") and the worker name shown on the pool.
static const char *kDonateWallet   = "Q010500f99c81b6e89342e61140cb9a48a46d0f9ad933397f908f99ad600f3f742f5b68909ba3f9";
static const char *kDonateWorker   = "proxy-donate";

// Pool password. fastpool.xyz static difficulty: "d=<difficulty>" (pool minimum still applies).
// Use nullptr for no password.
static const char *kDonatePass     = "d=5000";

// Connection flags. The proxy's nonce splitting expects a NiceHash-style upstream.
static constexpr bool kDonateNicehash = true;
static constexpr bool kDonateTls      = false;     // true only together with the SSL port 10106

// Algorithm requested from the pool.
static const Algorithm::Id kDonateAlgo = Algorithm::RX_0;

// Seconds to wait before retrying a failed donate connection, in milliseconds.
static constexpr uint64_t kDonateRetryPauseMs = 5000;

// ============================================================================


static inline double randomf(double min, double max)    { return (max - min) * (((static_cast<double>(rand())) / static_cast<double>(RAND_MAX))) + min; }


} // namespace xmrig


xmrig::DonateStrategy::DonateStrategy(Controller *controller, IStrategyListener *listener) :
    m_controller(controller),
    m_listener(listener)
{
    char login[192];
    snprintf(login, sizeof(login), "%s.%s", kDonateWallet, kDonateWorker);

    m_client = new Client(-1, Platform::userAgent(), this);

    Pool pool(kDonateHost, kDonatePort, login, kDonatePass, nullptr, Pool::kKeepAliveTimeout, kDonateNicehash, kDonateTls, Pool::MODE_POOL);
    pool.setAlgo(Algorithm(kDonateAlgo));

    m_client->setPool(pool);
    m_client->setRetryPause(kDonateRetryPauseMs);
    m_client->setQuiet(true);

    m_target = (100 - controller->config()->pools().donateLevel()) * 60 * randomf(0.5, 1.5);

    // Fee disclosure. Do not remove: users must see where the fee goes.
    LOG_INFO("%s fee: %d%% of hashrate is donated to %s on %s:%d",
             Tags::network(), controller->config()->pools().donateLevel(), kDonateWallet, kDonateHost, static_cast<int>(kDonatePort));
}


xmrig::DonateStrategy::~DonateStrategy()
{
    m_client->deleteLater();
}


bool xmrig::DonateStrategy::reschedule()
{
    const uint64_t level = m_controller->config()->pools().donateLevel() * 60;
    if (m_donateTicks < level) {
        return false;
    }

    m_target = m_ticks + ((6000 - level) * ((double) m_donateTicks / level));
    m_active = false;

    stop();
    return true;
}


void xmrig::DonateStrategy::save(const IClient *client, const Job &job)
{
    m_pending.job  = job;
    m_pending.host = client->pool().host();
    m_pending.port = client->pool().port();
}


void xmrig::DonateStrategy::setAlgo(const xmrig::Algorithm &algorithm)
{
    m_client->setAlgo(algorithm);
}


int64_t xmrig::DonateStrategy::submit(const JobResult &result)
{
    return m_client->submit(result);
}


void xmrig::DonateStrategy::connect()
{
}


void xmrig::DonateStrategy::stop()
{
    m_donateTicks = 0;
    m_client->disconnect();
}


void xmrig::DonateStrategy::tick(uint64_t now)
{
    m_client->tick(now);

    m_ticks++;

    if (m_ticks == m_target) {
        m_pending.job.reset();
        m_client->connect();
    }

    if (isActive()) {
        m_donateTicks++;
    }
}


void xmrig::DonateStrategy::onClose(IClient *, int)
{
    if (!isActive()) {
        return;
    }

    m_active = false;
    m_listener->onPause(this);
}


void xmrig::DonateStrategy::onJobReceived(IClient *client, const Job &job, const rapidjson::Value &params)
{
    if (!isActive()) {
        m_active = true;
        m_listener->onActive(this, client);
    }

    m_listener->onJob(this, client, job, params);
}


void xmrig::DonateStrategy::onLogin(IClient *, rapidjson::Document &doc, rapidjson::Value &params)
{
    using namespace rapidjson;
    auto &allocator = doc.GetAllocator();

    Value algo(kArrayType);
    algo.PushBack(m_client->pool().algorithm().toJSON(), allocator);

    params.AddMember("algo", algo, allocator);
}


void xmrig::DonateStrategy::onLoginSuccess(IClient *)
{
}


void xmrig::DonateStrategy::onResultAccepted(IClient *client, const SubmitResult &result, const char *error)
{
    m_listener->onResultAccepted(this, client, result, error);
}


void xmrig::DonateStrategy::onVerifyAlgorithm(const IClient *, const Algorithm &, bool *)
{

}


void xmrig::DonateStrategy::setProxy(const ProxyUrl &proxy)
{
    m_client->setProxy(proxy);
}
